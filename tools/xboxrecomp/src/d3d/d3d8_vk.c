/*
 * d3d8_vk.c -- the Direct3D 8 device the push-buffer translator draws
 * through, on Vulkan.
 *
 * This is not a general Direct3D 8 implementation. A title whose own Direct3D
 * was recompiled with it never calls this interface; the translator in
 * src/nv2a/nv2a_pgraph_d3d11.c does, and it uses a small part of it:
 *
 *   - render states for depth, stencil, blending, alpha test and colour mask;
 *   - four texture stages with address and filter modes;
 *   - textures created in the title's own format and filled through LockRect;
 *   - pre-transformed vertices (XYZRHW | DIFFUSE | TEX1) by DrawPrimitiveUP;
 *   - Clear, Present, and the back buffer read back for captures;
 *   - the extras beside the interface: NV2A vertex programs
 *     (d3d8_Nv2aProgramDraw), register combiners (d3d8_combiners_set_nv2a),
 *     the surface clip, the blend colour and point sprites.
 *
 * That part is implemented here and the rest of the vtable answers without
 * doing anything.
 *
 * The shaders are the ones the Direct3D 11 backend uses: the same HLSL text,
 * from the same generators, compiled to SPIR-V at run time by shaderc. So a
 * change to how a combiner or a vertex program is translated is made once.
 * With a cache folder set (d3d8_vk_set_cache_dir), the SPIR-V and the driver's
 * pipeline cache are kept there between runs (d3d8_vk_cache.h), so a shader
 * met in an earlier run is not compiled again.
 *
 * The picture is drawn into an off-screen target `render scale` times the
 * title's 640x480 and copied to the window at present, scaled and letterboxed.
 * Without a window (see d3d8_vk.h) it is drawn all the same.
 *
 * One thread draws: the push-buffer executor's. Nothing here is locked.
 */

#include "platform/android_hitch.h"
#include "platform/android_power25.h"
#include "d3d8_xbox.h"
#include "d3d8_swizzle.h"
#include "d3d8_combiners.h"
#include "d3d8_vk.h"
#include "d3d8_present.h"  /* d3d8_canvas_width */
#if defined(__ANDROID__)
#include "platform/android_perf.h"
#include "platform/android_sched.h"
#endif
#include "d3d8_readback.h"
#include "d3d8_vk_cache.h"
#if defined(__ANDROID__)
#include "d3d8_draw_state.h"
#include "d3d8_render_fast.h"
#include "d3d8_cpu146.h"
#endif
#include "win32_compat.h"   /* GetTickCount64 */

#if defined(__ANDROID__)
#include <android/native_window.h>
#include <dlfcn.h>
#include <adrenotools/driver.h>
#include <volk.h>
#else
#include <vulkan/vulkan.h>
#endif
#include <shaderc/shaderc.h>

#include <stdio.h>
#include <stdatomic.h>
#include "d3d8_quality145.h"
#include <stdlib.h>
#include <string.h>

#include "d3d8_cache_idle35.h"
#if defined(__ANDROID__)
static void pose_begin(void);
#endif

/* v22: driver-call wall time includes CPU execution and scheduling delay. */
static VkResult queue_submit22(VkQueue q,uint32_t n,const VkSubmitInfo *p,VkFence f){
    DJ_SCOPE22(DJ_SUBMIT22);
    VkResult r=vkQueueSubmit(q,n,p,f);return r;
}
static VkResult queue_present22(VkQueue q,const VkPresentInfoKHR *p){
    DJ_SCOPE22(DJ_PRESENT22);
    VkResult r=vkQueuePresentKHR(q,p);return r;
}
#define vkQueueSubmit queue_submit22
#define vkQueuePresentKHR queue_present22

#ifndef D3D_OK
#define D3D_OK ((HRESULT)0)
#endif
#ifndef D3DERR_INVALIDCALL
#define D3DERR_INVALIDCALL ((HRESULT)0x8876086CL)
#endif

UINT d3d8_format_bpp(D3DFORMAT fmt);

#define MAX_RS      512
#define STAGES      4
#define LOG(...)    do { fprintf(stderr, "[D3D8-VK] " __VA_ARGS__); fputc('\n', stderr); } while (0)

#if defined(__ANDROID__)
enum { ANDROID_LOADER_NONE, ANDROID_LOADER_SYSTEM, ANDROID_LOADER_CUSTOM };
static int s_android_loader;
static void *s_android_driver_handle;

static int android_system_loader(const char *reason)
{
    VkResult result;
    if (reason)
        LOG("Turnip unavailable (%s); falling back to the system Vulkan driver", reason);
    result = volkInitialize();
    if (result != VK_SUCCESS) {
        LOG("could not initialise Android's system Vulkan loader (%d)", (int)result);
        return 0;
    }
    s_android_loader = ANDROID_LOADER_SYSTEM;
    return 1;
}

static int android_vulkan_loader(void)
{
    const char *dir = getenv("DEFJAM_GPU_DRIVER_DIR");
    const char *name = getenv("DEFJAM_GPU_DRIVER_LIB");
    const char *hooks = getenv("DEFJAM_GPU_HOOK_DIR");
    PFN_vkGetInstanceProcAddr get_proc;
    char driver_dir[1024];
    size_t len;

    if (s_android_loader != ANDROID_LOADER_NONE)
        return 1;
    if (!dir || !*dir || !name || !*name)
        return android_system_loader(NULL);
    if (!hooks || !*hooks)
        return android_system_loader("native hook directory was not supplied");

    snprintf(driver_dir, sizeof driver_dir, "%s", dir);
    len = strlen(driver_dir);
    if (len && driver_dir[len - 1] != '/' && len + 1 < sizeof driver_dir) {
        driver_dir[len] = '/';
        driver_dir[len + 1] = 0;
    }
    s_android_driver_handle = adrenotools_open_libvulkan(
        RTLD_NOW | RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM,
        NULL, hooks, driver_dir, name, NULL, NULL);
    if (!s_android_driver_handle)
        return android_system_loader("the custom driver could not be opened");

    get_proc = (PFN_vkGetInstanceProcAddr)dlsym(s_android_driver_handle, "vkGetInstanceProcAddr");
    if (!get_proc)
        return android_system_loader("vkGetInstanceProcAddr is missing");
    volkInitializeCustom(get_proc);
    s_android_loader = ANDROID_LOADER_CUSTOM;
    LOG("custom Vulkan driver selected: %s", name);
    return 1;
}

static int android_fallback_after_probe(const char *reason)
{
    if (s_android_loader != ANDROID_LOADER_CUSTOM)
        return 0;
    s_android_loader = ANDROID_LOADER_NONE;
    return android_system_loader(reason);
}

int d3d8_vk_android_create_surface(void *instance, void *native_window, void *surface)
{
    VkAndroidSurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
    if (!instance || !native_window || !surface || !vkCreateAndroidSurfaceKHR)
        return 0;
    /* In C, void* converts to the platform window pointer expected by
     * VkAndroidSurfaceCreateInfoKHR. Avoid spelling ANativeWindow here: some
     * NDK 28 header combinations expose only the struct declaration. */
    ci.window = native_window;
    return vkCreateAndroidSurfaceKHR((VkInstance)instance, &ci, NULL,
                                      (VkSurfaceKHR *)surface) == VK_SUCCESS;
}
#endif

/* ── Host, settings ────────────────────────────────────────────────────── */

static D3D8VkHost s_host;
static int        s_have_host;

void d3d8_vk_set_host(const D3D8VkHost *host)
{
    s_have_host = host != NULL;
    if (host)
        s_host = *host;
}

static D3D8VkOverlay s_overlay;
static int            s_have_overlay;

void d3d8_vk_set_overlay(const D3D8VkOverlay *overlay)
{
    s_have_overlay = overlay != NULL && overlay->active && overlay->draw;
    if (overlay)
        s_overlay = *overlay;
}

/* The shader cache's folder (d3d8_vk.h). RECOMP_SHADER_CACHE overrides it: a
 * folder, or 0 / off for none. */
static char s_cache_dir[1024];
void d3d8_vk_set_cache_dir(const char *dir)
{
    snprintf(s_cache_dir, sizeof s_cache_dir, "%s", dir ? dir : "");
}

/* Bump when the SPIR-V for the same HLSL text would change: the shaderc
 * options in resources_make, the binding bases, the entry point. The text
 * itself (the translators' output) is in the key already. */
#define SHADER_CACHE_VERSION 1u

static unsigned s_render_scale = 1;
static unsigned s_render_height151;
static int      s_scaling, s_keep_aspect = 1, s_linear = 1, s_vsync;
static volatile float s_present_fps;
static unsigned s_aspect_num = 4, s_aspect_den = 3;
/* Widescreen canvas (d3d8_present.h): the title's target widened to num:den. */
static unsigned s_canvas_num, s_canvas_den;
/* Widescreen 2D placement for the next draws (nv2a_pb_exec.c, ws_place_batch). */
static float s_place_kx = 1.0f, s_place_bx = 0.0f;
float d3d8_GetCanvasScaleX(void);
float d3d8_GetCanvasScaleY(void);

void d3d8_present_enable_scaling(int enable)       { s_scaling = enable; }
void d3d8_present_set_render_scale(unsigned scale) { s_render_scale = scale < 1 ? 1 : scale > 4 ? 4 : scale; }
/* Startup only; 0 preserves existing integer-scale configurations. */
void d3d8_present_set_render_height151(unsigned height) {
    switch(height){case 320:case 360:case 480:case 540:case 720:case 960:case 1080:case 1440:case 1920:case 2160:s_render_height151=height;break;
    default:s_render_height151=0;break;}
}
void d3d8_present_set_canvas_aspect(unsigned num, unsigned den) { s_canvas_num = num; s_canvas_den = den; }
#if defined(__ANDROID__)
static _Atomic int touch_aspect16=13333;
int dj_touch_aspect16(void){return atomic_load(&touch_aspect16);}
#endif
void d3d8_present_set_aspect(int keep, unsigned num, unsigned den)
{
    s_keep_aspect = keep;
    if (num && den) { s_aspect_num = num; s_aspect_den = den; }
#if defined(__ANDROID__)
    atomic_store(&touch_aspect16,keep?(int)((uint64_t)s_aspect_num*10000/s_aspect_den):0);
#endif
}
void d3d8_present_set_vsync(int vsync)             { s_vsync = vsync; }
void d3d8_present_set_linear_filter(int linear)    { s_linear = linear; }
float d3d8_present_fps(void)                       { return s_present_fps; }
/* The title's own 60 Hz timer paces the frames here; the display never does. */
int  d3d8_present_display_paced(void)              { return 0; }
/* The title's gamma ramp, applied to what the window shows (gamma_pass below).
 * Captures read the picture before it and apply the ramp themselves. */
static float s_gamma[256][4];
static int   s_gamma_on, s_gamma_dirty;
/* Restart-only Android quality option. Off preserves the original pass. */
static int   s_fxaa;
static int s_quality_fxaa145;
static _Atomic unsigned s_quality_pending145;
void d3d8_vk_quality145(int fsr,int fxaa,int filter,int sharpness){
    if(filter<0||filter>5||sharpness<0||sharpness>200)return;
    unsigned bits=0x80000000u|(fsr?1u:0u)|(fxaa?2u:0u)|((unsigned)filter<<2)|((unsigned)sharpness<<5);
    atomic_store_explicit(&s_quality_pending145,bits,memory_order_release);
}
/* Restart-only host quality settings. Defaults preserve the original picture. */
static int s_upscale144, s_filter144, s_spatial34, s_preload144 = 1;
static unsigned s_anisotropy144 = 1;
static float s_anisotropy_max144 = 1.0f, s_sharpness144 = 0.8f;

void d3d8_gamma_set(const void *ramp)
{
    const D3DGAMMARAMP *r = ramp;
    int i, on = 0, changed = 0;
    if (!r)
        return;
    for (i = 0; i < 256; i++) {
        const float value[4] = { (float)r->red[i] / 65535.0f,
                                (float)r->green[i] / 65535.0f,
                                (float)r->blue[i] / 65535.0f, 1.0f };
        if (memcmp(s_gamma[i], value, sizeof value)) {
            memcpy(s_gamma[i], value, sizeof value);
            changed = 1;
        }
        if (r->red[i] != i * 257 || r->green[i] != i * 257 || r->blue[i] != i * 257)
            on = 1;
    }
    if (s_gamma_on != on) changed = 1;
    s_gamma_on = on;
    /* Reapplying the same ramp must not drain async frames or rewrite a shared
     * uniform buffer. A real ramp change retains the existing reader fence. */
    if (changed) s_gamma_dirty = 1;
}

static const char *g_window_title = "Xbox Game";
void xbox_D3D8SetWindowTitle(const char *title)    { if (title && *title) g_window_title = title; }
volatile int g_suppress_present = 0;

/* ── Vulkan state ──────────────────────────────────────────────────────── */

typedef struct {
    VkBuffer       buf;
    VkDeviceMemory mem;
    uint8_t       *map;
    VkDeviceSize   size, at, begin, end;
    int            coherent;    /* 0: host-cached only; invalidate before the CPU reads */
} Ring;

typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; uint64_t after; } Retired;

/* Two command/descriptor contexts, with disjoint halves of the existing
 * mapped rings. No second copy of the 132 MiB upload allocation. */
typedef struct {
    VkCommandPool pool;
    VkCommandBuffer cmd, cmd_up;
    VkFence fence;
    VkSemaphore acquired;
    VkDescriptorPool dpool;
#if defined(__ANDROID__)
    VkCommandBuffer replay9, replay_up9;
    VkSemaphore acquire9;
    VkFence spare9;
    int split_attempted12;
#endif
    uint64_t serial;
    int pending;
} VkFrameSlot;
static VkFrameSlot s_vk_frames[2];
static unsigned s_vk_frame_count = 1, s_vk_frame_slot;
static int s_vk_wide_rings, s_vk_present_ready;
static uint64_t g_submits_queued, g_submits_done;
static uint64_t g_fence_wait_ticks, g_acquire_ticks, g_present_ticks;
static uint64_t g_submit_ticks, g_pace_ticks;
static uint64_t g_async_submits, g_sync_submits, g_busy_fences;


#define MAX_TEX_LEVELS 15

typedef struct VkTex {
    IDirect3DTexture8 iface;
    LONG       ref;
    UINT       width, height;
    D3DFORMAT  format;
    BYTE      *sys;             /* what LockRect hands out: the title's bytes */
    UINT       pitch, sys_bytes;
    /* Mip chain (texture packs). Level 0 is sys/pitch; the others are owned here. */
    UINT       levels;
    BYTE      *lvl[MAX_TEX_LEVELS];
    UINT       lvl_pitch[MAX_TEX_LEVELS];
    uint32_t   have;            /* levels the title wrote since the image was made */
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
    uint64_t   used_frame;      /* last frame a draw sampled img */
} VkTex;

typedef struct {
    IDirect3DSurface8 iface;
    LONG  ref;
    BYTE *pixels;
} VkBackSurface;

/* Everything a pipeline is built from. Compared and hashed as bytes, so it
 * is cleared with memset before it is filled. */
typedef struct {
    uint32_t vs, ps;            /* shader ids, 1-based */
    uint8_t  layout;            /* 0 fixed vertex, else float4 attribute count */
    uint8_t  instanced;
    uint8_t  topology;
    uint8_t  blend, src, dst, op;
    uint8_t  cw;
    uint8_t  ztest, zfunc, zwrite;
    uint8_t  stencil, sfunc, sfail, szfail, spass;
} PipeKey;

typedef struct { PipeKey key; VkPipeline pipe; int used; } PipeEntry;
#define PIPE_SLOTS 1024

typedef struct { uint32_t hash, used; int points, failed; uint32_t shader; uint64_t last; } ProgEntry;
#define PROG_SLOTS 256
typedef struct { int used; NV2ACombinerState st; uint32_t shader; } CombEntry;
#define COMB_SLOTS 256
#define MAX_SHADERS 1024
/* Each HLSL text made into a module this run, by two hashes of it and its
 * stage: the same text gets the same module. Twice MAX_SHADERS, never full. */
typedef struct { uint64_t key, check; uint32_t id; } ShaderSeen;
#define SEEN_SLOTS (2 * MAX_SHADERS)

#if defined(__ANDROID__)
#define FRAME_SET_SLOTS 1024
static uint32_t frame_generation;
static uint32_t set_generation[FRAME_SET_SLOTS];
/* Like Black's frame-local descriptor map: dynamic UBO offsets are bound
 * separately, so image views + samplers identify a reusable set. */
typedef struct {
    VkImageView views[STAGES];
    VkSampler samplers[STAGES];
    VkDescriptorSet set;
} FrameSetEntry;
static FrameSetEntry s_frame_sets[FRAME_SET_SLOTS];
static FrameSetEntry *frame_set_slot(const VkImageView *views, const VkSampler *samplers)
{
    /* Compact bucket calculation; exact complete-handle comparisons below
     * remain authoritative, so collisions never reuse an incorrect set. */
    uint64_t mixed=0x9e3779b97f4a7c15ull;
    _Static_assert(sizeof(VkImageView)<=8&&sizeof(VkSampler)<=8,"Vulkan handle width");
    for(unsigned j=0;j<STAGES;j++){
        uint64_t view=0,sampler=0;
        memcpy(&view,&views[j],sizeof views[j]);memcpy(&sampler,&samplers[j],sizeof samplers[j]);
        mixed^=view+0x9e3779b97f4a7c15ull+(mixed<<6)+(mixed>>2);
        mixed^=sampler+0x517cc1b727220a95ull+(mixed<<6)+(mixed>>2);
    }
    uint32_t hash=(uint32_t)(mixed^(mixed>>32));
    /* Bound the cost even when a scene has many transient materials.
     * A collision miss falls through to a fresh descriptor allocation. */
    for(unsigned i=0;i<16;++i){
        unsigned slot=(hash+i)%FRAME_SET_SLOTS;
        FrameSetEntry *e=&s_frame_sets[slot];
        if(set_generation[slot]!=frame_generation){
            set_generation[slot]=frame_generation;
            e->set=VK_NULL_HANDLE;
            return e;
        }
        if(!e->set||(!memcmp(e->views,views,sizeof e->views)&&!memcmp(e->samplers,samplers,sizeof e->samplers)))return e;
    }
    return NULL; /* Full: retain normal descriptor allocation, never evict a live set. */
}
#endif

static struct {
    int ready;
    VkInstance       inst;
    VkPhysicalDevice phys;
    VkDevice         dev;
    uint32_t         qfam;
    VkQueue          queue;
    VkPhysicalDeviceMemoryProperties memprops;
    VkDeviceSize     ubo_align;

    VkSurfaceKHR     surface;
    VkSwapchainKHR   swap;
    VkImage          swap_img[8];
    uint32_t         swap_n;
    VkExtent2D       swap_ext;
    VkFormat         swap_fmt;
    /* The overlay's pass and, per swap-chain image, what it draws into. */
    VkRenderPass     ov_pass;
    VkFormat         ov_fmt;
    uint32_t         ov_gen;
    VkImageView      ov_view[8];
    VkFramebuffer    ov_fb[8];

    uint32_t lw, lh, scale, tw, th;         /* title size, scale, target size */
    VkFormat       depth_fmt;
    VkImage        color, depth;
    VkDeviceMemory color_mem, depth_mem;
    VkImageView    color_view, depth_view;
    VkRenderPass   pass;
    VkFramebuffer  fb;

    /* The picture after the gamma ramp, which is what the window is given. */
    VkImage        final;
    VkDeviceMemory final_mem;
    VkImageView    final_view;
    VkRenderPass   gamma_pass;
    VkFramebuffer  gamma_fb;
    VkDescriptorSetLayout gamma_dsl;
    VkPipelineLayout      gamma_pl;
    VkDescriptorPool      gamma_pool;
    VkDescriptorSet       gamma_set;
    VkPipeline            gamma_pipe;
    Ring                  gamma_ubo;

    VkCommandPool   pool;
    VkCommandBuffer cmd, cmd_up;
    VkFence         fence;
    VkSemaphore     acquired;       /* signalled when a swap-chain image is ours */
    VkSemaphore     present_done[8]; /* one per swap image, not per CPU frame */
    int      frame_open, in_pass;
    uint64_t frame;

    Ring vtx, idx, ubo, stage, readback;

    VkDescriptorSetLayout dsl;
    VkPipelineLayout      pl;
    VkDescriptorPool      dpool;
    VkSampler             samplers[4][4][2][2][3];
    VkImage        dummy;
    VkDeviceMemory dummy_mem;
    VkImageView    dummy_view;

    shaderc_compiler_t        sc;
    shaderc_compile_options_t sc_opts;
    VkPipelineCache pcache;
    VkcDevice       pcache_dev;
    uint32_t        pcache_new;     /* pipelines made since the cache was last written */
    uint64_t        pcache_hash;    /* of the data last read or written: unchanged is not written */
    ULONGLONG       pcache_last_new;
    /* What shaders and pipelines cost: counts and microseconds. */
    uint32_t spv_hits, spv_misses, spv_reused, pipes_made;
    uint64_t spv_load_us, spv_compile_us, pipes_us;
    uint32_t perf_printed;
    VkShaderModule shaders[MAX_SHADERS];
    uint32_t       shader_n;
    ShaderSeen     seen[SEEN_SLOTS];
    uint32_t       vs_fixed, ps_tex, ps_notex;

    PipeEntry pipes[PIPE_SLOTS];
#if defined(__ANDROID__)
    PipeEntry *last_pipe; /* device-owned table; cleared with vk at teardown */
#endif
    ProgEntry progs[PROG_SLOTS];
    int       prog_n;
    uint64_t  prog_tick;
    CombEntry combs[COMB_SLOTS];
#if defined(__ANDROID__)
    CombEntry *last_comb;
#endif

    Retired  retired[1024];
    int      retired_n;

    /* What the command buffer currently has bound. */
    VkPipeline      bound_pipe;
    VkDescriptorSet bound_set;
    VkImageView     set_views[STAGES];
    VkSampler       set_samplers[STAGES];
    uint32_t        dyn_off[3];
    int             scissor_dirty;
    VkRect2D        emitted_scissor;
    int             emitted_scissor_valid;

    /* Device state as the translator set it. */
    DWORD  rs[MAX_RS];
    DWORD  tss[STAGES][32];
    VkSampler stage_sampler[STAGES];
    VkTex *tex[STAGES];
    uint32_t scissor[4];            /* x, y, w, h in title pixels; w 0 = none */
    float  blend_color[4];
    int    points;
    float  point_size;
    uint32_t consts_version;
    uint32_t consts_off;
    int      consts_frame_valid;
} vk;

#if defined(__ANDROID__)
static D3D8DrawState s_draw_state;
static uint64_t s_draw_checks, s_state_commands, s_state_skipped;
static VkBuffer s_index_bound138;
static uint64_t s_index_checks138,s_index_skips138;
static D3D8UniformMemo s_ps_uniform, s_frame_uniform;
static D3D8PSKey146 s_ps_key146;
/* Reuse alternating materials within a single uniform ring slice. */
typedef struct { D3D8PSKey146 key; uint32_t generation,offset; } MaterialSlot;
static MaterialSlot material_slots[64];
static unsigned material_slot(const D3D8PSKey146 *key){
    const unsigned char *bytes=(const unsigned char *)key;
    uint32_t hash=0;
    for(size_t i=0;i<sizeof(*key);i+=8)hash=hash*33u+bytes[i];
    return (hash^(hash>>8))&63u;
}
static int s_ps_key_valid146;
static ProgEntry *s_prog_recent146;
static uint64_t s_ps_checks146,s_ps_early146,s_prog_checks146,s_prog_hits146,s_comb_hash146;
static uint64_t s_uniform_copies, s_uniform_reuses, s_uniform_bytes_saved;
static uint64_t s_comb_recent_hits, s_comb_lookups, s_comb_builds;
static int render_fast_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("RECOMP_RENDER_FAST");
        enabled = !value || strcmp(value, "0");
    }
    return enabled;
}
#endif

static IDirect3DDevice8 g_device;
static int g_device_made;

/* ── Small helpers ─────────────────────────────────────────────────────── */

#define VKC(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
    LOG("%s failed (%d) at line %d", #call, (int)r_, __LINE__); } } while (0)

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < vk.memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (vk.memprops.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return 0;
}

static uint32_t mem_type_any(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
{
    uint32_t i;
    for (i = 0; i < vk.memprops.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = vk.memprops.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & want) == want && !(f & avoid))
            return i;
    }
    return UINT32_MAX;
}

/* `readback`: the CPU reads this buffer, so prefer host-cached memory. Plain
 * host-visible memory can be uncached (write-combined) -- the Steam Deck's APU
 * is one -- where reading a picture back costs hundreds of milliseconds.
 * Without a cached type the buffer is the plain one it always was. */
static int ring_make_ex_impl123(Ring *r, VkDeviceSize size, VkBufferUsageFlags usage, int readback)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    void *p = NULL;
    uint32_t type = UINT32_MAX;
    int coherent = 1;

    bi.size = size;
    bi.usage = usage;
    if (vkCreateBuffer(vk.dev, &bi, NULL, &r->buf) != VK_SUCCESS)
        return 0;
    vkGetBufferMemoryRequirements(vk.dev, r->buf, &mr);
    ai.allocationSize = mr.size;
    if (readback) {
        type = mem_type_any(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                            | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
        if (type == UINT32_MAX) {
            type = mem_type_any(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
            coherent = 0;
        }
    }
    if (type == UINT32_MAX) {
        type = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        coherent = 1;
    }
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(vk.dev, &ai, NULL, &r->mem) != VK_SUCCESS
            || vkBindBufferMemory(vk.dev, r->buf, r->mem, 0) != VK_SUCCESS
            || vkMapMemory(vk.dev, r->mem, 0, size, 0, &p) != VK_SUCCESS)
        return 0;
    r->map = p;
    r->size = size;
    r->at = 0;
    r->coherent = coherent;
    return 1;
}
static int ring_make_ex(Ring *r, VkDeviceSize size, VkBufferUsageFlags usage, int readback)
{
    unsigned token=dj_trace(DJ_ALLOC);
    int result=ring_make_ex_impl123(r,size,usage,readback);
    dj_trace_end(token);return result;
}


static int ring_make(Ring *r, VkDeviceSize size, VkBufferUsageFlags usage)
{
    return ring_make_ex(r, size, usage, 0);
}

/* Make a finished GPU write visible to the CPU (a no-op on coherent memory). */
static void ring_invalidate(const Ring *r)
{
    VkMappedMemoryRange range = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
    if (r->coherent)
        return;
    range.memory = r->mem;
    range.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(vk.dev, 1, &range);
}

static int image_make_levels(uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage,
                             VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem,
                             VkImageView *view)
{
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };

    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = levels; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    if (vkCreateImage(vk.dev, &ii, NULL, img) != VK_SUCCESS)
        return 0;
    vkGetImageMemoryRequirements(vk.dev, *img, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(vk.dev, &ai, NULL, mem) != VK_SUCCESS
            || vkBindImageMemory(vk.dev, *img, *mem, 0) != VK_SUCCESS)
        return 0;
    vi.image = *img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = 1;
    return vkCreateImageView(vk.dev, &vi, NULL, view) == VK_SUCCESS;
}

static int image_make(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                      VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem,
                      VkImageView *view)
{
    return image_make_levels(w, h, 1, fmt, usage, aspect, img, mem, view);
}

#include "d3d8_vk_barrier144.h"

static void image_layout_levels(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                                VkImageLayout from, VkImageLayout to, uint32_t base, uint32_t count)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.baseMipLevel = base;
    b.subresourceRange.levelCount = count;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkPipelineStageFlags src144=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,dst144=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkAccessFlags read144=0,write144=0;
    int precise144=1;
#if defined(__ANDROID__)
    precise144=render_fast_enabled(); /* Existing Mali/PowerVR conservative path keeps broad barriers. */
#endif
    static int configured144=-1;
    if(configured144<0){const char *e=getenv("RECOMP_VK_BARRIERS144");configured144=!e||strcmp(e,"0");}
    if(precise144&&configured144&&layout_scope144(from,&src144,&read144)&&layout_scope144(to,&dst144,&write144)){
        b.srcAccessMask=read144;b.dstAccessMask=write144;s_barrier_precise144++;
    }else{src144=dst144=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;s_barrier_broad144++;}
    vkCmdPipelineBarrier(cb,src144,dst144,0,0,NULL,0,NULL,1,&b);
}

static void image_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                         VkImageLayout from, VkImageLayout to)
{
    image_layout_levels(cb, img, aspect, from, to, 0, 1);
}

static void retire(VkImage img, VkDeviceMemory mem, VkImageView view)
{
    if (!img)
        return;
    if (vk.retired_n < (int)(sizeof vk.retired / sizeof vk.retired[0])) {
        Retired *r = &vk.retired[vk.retired_n++];
        r->img = img; r->mem = mem; r->view = view;
        r->after = g_submits_queued + (vk.frame_open ? 1u : 0u);
    }
    /* Past that the image leaks rather than being destroyed while a command
     * buffer may still name it; a frame does not replace a thousand textures. */
}

/* ── Frames ────────────────────────────────────────────────────────────── */

/* Reclaim only resources whose last possible submit has really finished. */
static void frame_collect_retired(void)
{
    int keep = 0;
    for (int i = 0; i < vk.retired_n; ++i) {
        Retired r = vk.retired[i];
        if (r.after <= g_submits_done) {
            vkDestroyImageView(vk.dev, r.view, NULL);
            vkDestroyImage(vk.dev, r.img, NULL);
            vkFreeMemory(vk.dev, r.mem, NULL);
        } else vk.retired[keep++] = r;
    }
    vk.retired_n = keep;
}

static int frame_wait_slot(unsigned slot)
{
    VkFrameSlot *f = &s_vk_frames[slot];
    if (f->pending) {
        LARGE_INTEGER a, b;
        VkResult result;
        QueryPerformanceCounter(&a);
        result=vkGetFenceStatus(vk.dev,f->fence);
        if(result==VK_NOT_READY){
            ++g_busy_fences;
            result=vkWaitForFences(vk.dev,1,&f->fence,VK_TRUE,UINT64_MAX);
        }
        QueryPerformanceCounter(&b);
        g_fence_wait_ticks += (uint64_t)(b.QuadPart - a.QuadPart);
        if (result != VK_SUCCESS) {
            LOG("frame fence wait failed (%d); resources retained", (int)result);
            return 0;
        }
        if (g_submits_done < f->serial) g_submits_done = f->serial;
        f->pending = 0;
    }
    frame_collect_retired();
    return 1;
}

static void frame_poll_completed(void)
{
    for (unsigned i = 0; i < s_vk_frame_count; ++i) {
        VkFrameSlot *f = &s_vk_frames[i];
        if (f->pending && vkGetFenceStatus(vk.dev, f->fence) == VK_SUCCESS) {
            if (g_submits_done < f->serial) g_submits_done = f->serial;
            f->pending = 0;
        }
    }
    frame_collect_retired();
}

static int frame_drain_pending(void)
{
    for (unsigned i = 0; i < s_vk_frame_count; ++i)
        if (!frame_wait_slot(i)) return 0;
    return 1;
}

static void frame_ring_slice(Ring *r)
{
    VkDeviceSize span = s_vk_frame_count > 1 && !s_vk_wide_rings ? r->size / 2 : r->size;
    r->begin = span == r->size ? 0 : span * s_vk_frame_slot;
    r->end = r->begin + span;
    r->at = r->begin;
}

static uint32_t s_alloc_w25,s_alloc_h25;
static void power_active_rect25(void){
#if defined(__ANDROID__)
    if(!s_alloc_w25||!s_alloc_h25)return;
    int want=defjam_power25_resolution();
    /* Post effects sample normalized UVs against allocation dimensions.
     * Until that path supports an active rectangle, defer reduction there. */
    int direct=!s_gamma_on&&!s_fxaa&&!s_quality_fxaa145&&!s_upscale144&&!s_filter144&&!s_spatial34&&!atomic_load(&s_quality_pending145);
    uint32_t w=s_alloc_w25,h=s_alloc_h25;
    if(want&&direct&&h>480){h=480;w=(uint32_t)(((uint64_t)s_alloc_w25*h+s_alloc_h25/2)/s_alloc_h25);w=(w+1u)&~1u;if(w>s_alloc_w25)w=s_alloc_w25;}
    if(vk.tw!=w||vk.th!=h){vk.tw=w;vk.th=h;vk.scissor_dirty=1;LOG("[RES25] active=%ux%u allocation=%ux%u; original aspect, no reallocation or clock change",w,h,s_alloc_w25,s_alloc_h25);}
    defjam_power25_resolution_applied(h<=480);
    static int warned;
    if(want&&!direct&&!warned){warned=1;LOG("[RES25] adaptive rectangle deferred: post/gamma/FXAA active; cap40 waits for confirmed480p");}
#endif
}

static void frame_begin(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkFrameSlot *f = &s_vk_frames[s_vk_frame_slot];
    if (vk.frame_open) return;
    defjam_power25_work_begin();
    power_active_rect25();
    // Reuse only this context; the other frame may still be executing.
    if (!frame_wait_slot(s_vk_frame_slot)) return;
    vk.pool = f->pool; vk.cmd = f->cmd; vk.cmd_up = f->cmd_up;
    vk.fence = f->fence; vk.acquired = f->acquired; vk.dpool = f->dpool;
    VKC(vkResetCommandPool(vk.dev, vk.pool, 0));
    VKC(vkResetDescriptorPool(vk.dev, vk.dpool, 0));
#if defined(__ANDROID__)
    if(++frame_generation==0){
        memset(set_generation,0,sizeof set_generation);
        memset(material_slots,0,sizeof material_slots);
        frame_generation=1;
    }
    s_ps_uniform.valid = s_frame_uniform.valid = 0;
    s_ps_key_valid146 = 0;
#endif
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKC(vkBeginCommandBuffer(vk.cmd, &bi));
    VKC(vkBeginCommandBuffer(vk.cmd_up, &bi));
    frame_ring_slice(&vk.vtx); frame_ring_slice(&vk.idx);
    frame_ring_slice(&vk.ubo); frame_ring_slice(&vk.stage);
    vk.frame_open = 1;
    vk.in_pass = 0;
    vk.bound_pipe = VK_NULL_HANDLE;
    vk.bound_set = VK_NULL_HANDLE;
#if defined(__ANDROID__)
    s_draw_state.valid = 0; s_index_bound138=VK_NULL_HANDLE;
#endif
    vk.consts_frame_valid = 0;
    vk.frame++;
#if defined(__ANDROID__)
    pose_begin();
#endif
}

static void pass_begin(void)
{
    VkRenderPassBeginInfo rp = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    VkViewport vp;

    frame_begin();
    if (vk.in_pass)
        return;
    rp.renderPass = vk.pass;
    rp.framebuffer = vk.fb;
    rp.renderArea.extent.width = vk.tw;
    rp.renderArea.extent.height = vk.th;
    vkCmdBeginRenderPass(vk.cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    /* The shaders produce Direct3D clip space, y up. A viewport with a
     * negative height turns that the right way for Vulkan. */
    vp.x = 0.0f; vp.y = (float)vk.th;
    vp.width = (float)vk.tw; vp.height = -(float)vk.th;
    vp.minDepth = 0.0f; vp.maxDepth = 1.0f;
    vkCmdSetViewport(vk.cmd, 0, 1, &vp);
    vk.in_pass = 1;
    vk.emitted_scissor_valid = 0;
    vk.bound_pipe = VK_NULL_HANDLE;
    vk.bound_set = VK_NULL_HANDLE;
#if defined(__ANDROID__)
    s_draw_state.valid=0; s_index_bound138=VK_NULL_HANDLE;
#endif
    vk.scissor_dirty = 1;
}

static void pass_end(void)
{
    if (vk.in_pass) {
        vkCmdEndRenderPass(vk.cmd);
        vk.in_pass = 0;
    }
}

/* Uploads precede draws; presentation may return with the work pending.
 * Copies, overflow and other CPU consumers retain a synchronous path. */
#if defined(__ANDROID__)
static int s_surface_lost;
#include "d3d8_pose_snapshot.h"
#include "d3d8_video_mix.h"
extern int dj_movie_note(void);
extern int dj_movie_steps13(void);
static struct {
    uint32_t rgba[2][DJ_MOVIE_W*DJ_MOVIE_H];
    unsigned phase,steps;
    uint64_t started;
    unsigned slot,format,ready,bound;
    uint64_t frame,last_ms;
    VkDeviceSize at;
    VkImage image;
} movie7;
static int movie_ready7(void){
    return movie7.ready && movie7.bound && movie7.frame==vk.frame;
}
static void movie_write7(int restore);
/* Allocate only on the first eligible offline combat pair per slot.
 * No startup allocations or changes to render passes. */
static int split_ready12(VkFrameSlot *slot){
    if(slot->replay9)return 1;
    if(slot->split_attempted12)return 0;
    slot->split_attempted12=1;
    if(getenv("RECOMP_POSE_FENCED9"))return 0;
    VkCommandBufferAllocateInfo ai={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    VkSemaphoreCreateInfo si={VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fi={VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBuffer cbs[2];
    VkFence fence=VK_NULL_HANDLE;
    VkSemaphore sem=VK_NULL_HANDLE;
    ai.commandPool=slot->pool;
    ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount=2;
    if(vkCreateFence(vk.dev,&fi,NULL,&fence)!=VK_SUCCESS)return 0;
    if(vkCreateSemaphore(vk.dev,&si,NULL,&sem)!=VK_SUCCESS){
        vkDestroyFence(vk.dev,fence,NULL);return 0;
    }
    if(vkAllocateCommandBuffers(vk.dev,&ai,cbs)!=VK_SUCCESS){
        vkDestroySemaphore(vk.dev,sem,NULL);
        vkDestroyFence(vk.dev,fence,NULL);return 0;
    }
    slot->spare9=fence;slot->acquire9=sem;
    slot->replay9=cbs[0];slot->replay_up9=cbs[1];
    return 1;
}
static void pose_commands9(void){
    VkFrameSlot *f=&s_vk_frames[s_vk_frame_slot];
    vk.cmd=f->replay9;
    vk.cmd_up=f->replay_up9;
    vk.acquired=f->acquire9;
}
static void pose_order9(void){
    /* Serialize shared attachment and snapshot reuse on the graphics queue. */
    VkMemoryBarrier dep={VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    dep.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;
    dep.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(vk.cmd_up,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,1,&dep,0,NULL,0,NULL);
}
#include "d3d8_pose_replay.h"
#ifdef VK_GOOGLE_display_timing
extern uint64_t dj_clock14(void);
static int timing14;
static uint32_t present_id14;
static PairClock14 pair14;
#endif
static unsigned split_count9,fallback_count9;
#endif
static VkResult frame_submit_commands(VkSemaphore wait, VkSemaphore signal, int synchronous)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkCommandBuffer cbs[2];
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkFrameSlot *f = &s_vk_frames[s_vk_frame_slot];
    VkResult result;
    if (!vk.frame_open) return VK_SUCCESS;
    pass_end();
    VKC(vkEndCommandBuffer(vk.cmd_up));
    VKC(vkEndCommandBuffer(vk.cmd));
    cbs[0] = vk.cmd_up; cbs[1] = vk.cmd;
    si.commandBufferCount = 2; si.pCommandBuffers = cbs;
    if (wait) {
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &wait;
        si.pWaitDstStageMask = &stage;
    }
    if (signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &signal; }
    VkFence submit_fence=f->fence;
#if defined(__ANDROID__)
    if(vk.cmd==f->replay9 && f->replay9)submit_fence=f->spare9;
#endif
    result = vkResetFences(vk.dev, 1, &submit_fence);
    if (result == VK_SUCCESS) result = vkQueueSubmit(vk.queue, 1, &si, submit_fence);
    vk.frame_open = 0;
    if (result != VK_SUCCESS) {
        LOG("frame submit failed (%d); not presenting an unsignalled image", (int)result);
        return result;
    }
#if defined(__ANDROID__)
    /* The later fence covers both submissions on vk.queue. Rotate only on
     * success: an aborted replay still leaves the midpoint fence tracked. */
    if(submit_fence!=f->fence){
        f->spare9=f->fence;
        vk.fence=f->fence=submit_fence;
    }
#endif
    f->serial = ++g_submits_queued; f->pending = 1;
    if (synchronous) {
        ++g_sync_submits;
        if (!frame_wait_slot(s_vk_frame_slot)) return VK_ERROR_DEVICE_LOST;
    } else ++g_async_submits;
    return VK_SUCCESS;
}

/* Submit first, then cap presentation. This also caps a covered swapchain's
 * no-image path, without presenting an image whose acquire/submit failed. */
static VkResult frame_submit_present(VkSemaphore wait, VkSemaphore signal, int synchronous, int pace)
{
    LARGE_INTEGER begin, end;
    QueryPerformanceCounter(&begin);
    VkResult result = frame_submit_commands(wait, signal, synchronous);
    QueryPerformanceCounter(&end);
    g_submit_ticks += (uint64_t)(end.QuadPart - begin.QuadPart);
    if (result != VK_SUCCESS) return result;
#if defined(__ANDROID__)
    if (pace) {
        /* The GPU executes during the limiter wait. Fences, semaphores and
         * resource retirement retain exactly the same ownership rules. */
        extern void defjam_android_pace_present(void);
        QueryPerformanceCounter(&begin);
        defjam_android_pace_present();
        QueryPerformanceCounter(&end);
        g_pace_ticks += (uint64_t)(end.QuadPart - begin.QuadPart);
    }
#else
    (void)pace;
#endif
    return result;
}

static void frame_submit(void)
{
#if defined(__ANDROID__)
    poses.interrupted=1;
    poses.enabled=0;
#endif
    (void)frame_submit_commands(VK_NULL_HANDLE, VK_NULL_HANDLE, 1);
    (void)frame_drain_pending();
}

static void frame_advance(void)
{
    s_vk_frame_slot = (s_vk_frame_slot + 1) % s_vk_frame_count;
    s_vk_wide_rings = 0;
}

/* Space in a ring, flushing the frame so far when it is full. The rings are
 * sized so that a frame does not fill them; the flush is the safety net. A flush ends
 * the render pass, so callers take all their space before they bind. */
static VkDeviceSize ring_take(Ring *r, VkDeviceSize bytes, VkDeviceSize align)
{
    VkDeviceSize at = (r->at + align - 1) / align * align;
    if (at + bytes > r->end) {
        int wide = bytes > r->end - r->begin;
        frame_submit();
        // A large original-size upload is still supported: drain both
        // contexts, borrow the full rings, and finish this frame synchronously.
        if (wide) s_vk_wide_rings = 1;
        frame_begin();
        at = (r->at + align - 1) / align * align;
    }
    r->at = at + bytes;
    return at;
}

/* Reserve all of a draw before copying any of it. An index/UBO overflow
 * must not reset a vertex range already copied for that still-unbound draw. */
static int ring_fits(const Ring *r, VkDeviceSize bytes, VkDeviceSize align)
{
    VkDeviceSize at = (r->at + align - 1) / align * align;
    return at <= r->end && bytes <= r->end - at;
}

static void draw_reserve(VkDeviceSize vertices, VkDeviceSize indices, VkDeviceSize uniforms)
{
    frame_begin();
    if (!ring_fits(&vk.vtx, vertices, 16) || !ring_fits(&vk.idx, indices, 2)
        || !ring_fits(&vk.ubo, uniforms, vk.ubo_align)) {
        frame_submit();
        if (vertices > vk.vtx.end - vk.vtx.begin || indices > vk.idx.end - vk.idx.begin
            || uniforms > vk.ubo.end - vk.ubo.begin) s_vk_wide_rings = 1;
        frame_begin();
    }
}

/* ── Shaders ───────────────────────────────────────────────────────────── */

/* The vertex shader's output and the pixel shader's input, as both
 * generators declare them. Kept in one place for the built-in shaders. */
#define VS_OUT_DECL \
    "struct VS_OUT {\n" \
    "    float4 pos      : SV_POSITION;\n" \
    "    float4 diffuse  : COLOR0;\n" \
    "    float4 specular : COLOR1;\n" \
    "    float3 tex0     : TEXCOORD0;\n" \
    "    float3 tex1     : TEXCOORD1;\n" \
    "    float3 tex2     : TEXCOORD2;\n" \
    "    float3 tex3     : TEXCOORD3;\n" \
    "    float  fog      : TEXCOORD4;\n" \
    "    float4 viewpos  : TEXCOORD5;\n" \
    "    float  psize    : TEXCOORD6;\n" \
    "};\n"

/* Pre-transformed vertices: the title's pixels to clip space, as the Direct3D
 * 11 backend's fixed-function shader does for FLAG_PRETRANSFORMED. The colour
 * arrives through a BGRA vertex format, so it is already in r,g,b,a order. */
/* VKCOMPAT133: fixed-function colour formats are queried, not inferred from
 * the vendor name. The RGBA fallback preserves BGRA byte semantics in HLSL. */
static int s_fixed_color_rgba133;
static const char s_vs_fixed[] =
    "cbuffer VshFrame : register(b2) { float4 Screen; float4 TexScale; };\n"
    "struct VS_IN { float4 pos : ATTR0; float4 color : ATTR1; float2 uv : ATTR2; };\n"
    VS_OUT_DECL
    "VS_OUT main(VS_IN i) {\n"
    "    VS_OUT o;\n"
    "    o.pos = float4(i.pos.x * Screen.x - TexScale.w, 1.0 - i.pos.y * Screen.y, i.pos.z, 1.0);\n"
    "    if (i.pos.w != 0.0) o.pos /= i.pos.w;\n"
    "    o.diffuse = i.color;\n"
    "    o.specular = float4(0, 0, 0, 0);\n"
    "    o.tex0 = float3(i.uv, 0);\n"
    "    o.tex1 = float3(0, 0, 0); o.tex2 = float3(0, 0, 0); o.tex3 = float3(0, 0, 0);\n"
    "    o.fog = 1.0;\n"
    "    o.viewpos = float4(0, 0, 0, 1);\n"
    "    o.psize = 0.0;\n"
    "    return o;\n"
    "}\n";

/* No combiner program: stage 0 modulates the diffuse colour, or the diffuse
 * colour alone when nothing is bound there. The constants block is the
 * combiner shaders', so one buffer serves both. */
#define PS_FIXED_HEAD \
    "cbuffer CombinerCB : register(b0) {\n" \
    "    float4 c0[8]; float4 c1[8]; float4 fc0; float4 fc1; float4 fog_color;\n" \
    "    float alpha_ref; uint alpha_func; uint alpha_test_enable; uint fog_enable;\n" \
    "    uint4 alpha_only;\n" \
    "};\n" \
    "struct PS_IN {\n" \
    "    float4 pos : SV_POSITION; float4 color0 : COLOR0; float4 color1 : COLOR1;\n" \
    "    float3 tc0 : TEXCOORD0; float3 tc1 : TEXCOORD1; float3 tc2 : TEXCOORD2; float3 tc3 : TEXCOORD3;\n" \
    "};\n"
#define PS_FIXED_TAIL \
    "    if (alpha_test_enable) {\n" \
    "        bool pass = true;\n" \
    "        if      (alpha_func == 1u) pass = false;\n" \
    "        else if (alpha_func == 2u) pass = (result.a <  alpha_ref);\n" \
    "        else if (alpha_func == 3u) pass = (result.a == alpha_ref);\n" \
    "        else if (alpha_func == 4u) pass = (result.a <= alpha_ref);\n" \
    "        else if (alpha_func == 5u) pass = (result.a >  alpha_ref);\n" \
    "        else if (alpha_func == 6u) pass = (result.a != alpha_ref);\n" \
    "        else if (alpha_func == 7u) pass = (result.a >= alpha_ref);\n" \
    "        if (!pass) discard;\n" \
    "    }\n" \
    "    return result;\n" \
    "}\n"
static const char s_ps_tex[] =
    "Texture2D tex0 : register(t0);\nSamplerState samp0 : register(s0);\n"
    PS_FIXED_HEAD
    "float4 main(PS_IN input) : SV_TARGET {\n"
    "    float4 result = tex0.Sample(samp0, input.tc0.xy) * input.color0;\n"
    PS_FIXED_TAIL;
static const char s_ps_notex[] =
    PS_FIXED_HEAD
    "float4 main(PS_IN input) : SV_TARGET {\n"
    "    float4 result = input.color0;\n"
    PS_FIXED_TAIL;

static uint64_t usec_now(void)
{
    LARGE_INTEGER q, f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    return (uint64_t)((double)q.QuadPart * 1e6 / (double)f.QuadPart);
}

/* The module already made from this text this run, or the slot to note it in.
 * Different programs (a vertex program's hash, a combiner state) often
 * translate to the same text; they share one module, and so their pipelines. */
static ShaderSeen *shader_seen(const char *hlsl, size_t len, int vertex)
{
    uint8_t st = (uint8_t)(vertex ? 1 : 0);
    uint64_t key = vkc_hash64(hlsl, len, vkc_hash64(&st, 1, VKC_HASH_SEED));
    uint64_t check = vkc_hash64(hlsl, len, 0x9e3779b97f4a7c15ull ^ st);
    uint32_t i;

    for (i = 0; i < SEEN_SLOTS; i++) {
        ShaderSeen *e = &vk.seen[(key + i) % SEEN_SLOTS];
        if (!e->id) {
            e->key = key;
            e->check = check;
            return e;
        }
        if (e->key == key && e->check == check)
            return e;
    }
    return NULL;
}

/* Compile HLSL to a shader module, or take the SPIR-V an earlier run made from
 * the same text. Returns its id (1-based), 0 on failure. */
static void warm_note_shader144(const char *,size_t,int,uint32_t);
static void warm_note_pipe144(const PipeKey *);
static uint32_t shader_make_impl123(const char *hlsl, int vertex, const char *name)
{
    shaderc_compilation_result_t res;
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    uint32_t id = 0, *cached;
    size_t len = strlen(hlsl), bytes;
    uint64_t t0 = usec_now();
    ShaderSeen *seen = shader_seen(hlsl, len, vertex);

    if (seen && seen->id) {
        vk.spv_reused++;
        warm_note_shader144(hlsl,len,vertex,seen->id);
        return seen->id;
    }
    if (vk.shader_n >= MAX_SHADERS)
        return 0;
    cached = vkc_spirv_load(hlsl, len, vertex, &bytes);
    if (cached) {
        ci.codeSize = bytes;
        ci.pCode = cached;
        if (vkCreateShaderModule(vk.dev, &ci, NULL, &vk.shaders[vk.shader_n]) == VK_SUCCESS)
            id = ++vk.shader_n;
        free(cached);
        if (id) {
            vk.spv_hits++;
            vk.spv_load_us += usec_now() - t0;
            if (seen)
                seen->id = id;
            warm_note_shader144(hlsl,len,vertex,id);
            return id;
        }
    }
    res = shaderc_compile_into_spv(vk.sc, hlsl, len,
                                   vertex ? shaderc_vertex_shader : shaderc_fragment_shader,
                                   name, "main", vk.sc_opts);
    if (shaderc_result_get_compilation_status(res) != shaderc_compilation_status_success) {
        static int told;
        if (told++ < 6)
            LOG("%s did not compile: %s", name, shaderc_result_get_error_message(res));
    } else {
        ci.codeSize = shaderc_result_get_length(res);
        ci.pCode = (const uint32_t *)shaderc_result_get_bytes(res);
        if (vkCreateShaderModule(vk.dev, &ci, NULL, &vk.shaders[vk.shader_n]) == VK_SUCCESS) {
            id = ++vk.shader_n;
            vkc_spirv_store(hlsl, len, vertex, ci.pCode, ci.codeSize);
            if (seen)
                seen->id = id;
        }
    }
    shaderc_result_release(res);
    vk.spv_misses++;
    vk.spv_compile_us += usec_now() - t0;
    warm_note_shader144(hlsl,len,vertex,id);
    return id;
}
static uint32_t shader_make(const char *hlsl, int vertex, const char *name)
{
    unsigned token=dj_trace(DJ_SHADER);
    uint32_t result=shader_make_impl123(hlsl,vertex,name);
    dj_trace_end(token);return result;
}


/* The combiner program in force as a pixel shader, 0 for none. */
static uint32_t combiner_shader(void)
{
    DJ_SCOPE22(DJ_COMBINER22);
    const NV2ACombinerState *st = d3d8_combiners_nv2a_state();
    uint32_t h = 2166136261u, i, slot;
    const uint8_t *b = (const uint8_t *)st;

    if (!st)
        return 0;
#if defined(__ANDROID__)
    NV2ACombinerState code;
    if (render_fast_enabled()) {
        d3d8_combiner_code_key(&code, st);
        st = &code;
        b = (const uint8_t *)st;
        if (vk.last_comb && vk.last_comb->used
                && !memcmp(&vk.last_comb->st, st, sizeof *st)) {
            ++s_comb_recent_hits;
            return vk.last_comb->shader;
        }
    }
    ++s_comb_lookups;
#endif
#if defined(__ANDROID__)
    if (render_fast_enabled()) { h=d3d8_state_hash146(st,sizeof *st);++s_comb_hash146; }
    else
#endif
    for (i = 0; i < sizeof *st; i++)
        h = (h ^ b[i]) * 16777619u;
    for (i = 0; i < COMB_SLOTS; i++) {
        CombEntry *e = &vk.combs[(h + i) % COMB_SLOTS];
        if (!e->used) {
            static char hlsl[32768];
            if (d3d8_combiners_generate_hlsl(st, hlsl, (int)sizeof hlsl) < 0)
                return 0;
            {
                /* RECOMP_COMBINER_DUMP=<n>: the first n generated shaders. */
                static int left = -1;
                if (left < 0) {
                    const char *env = getenv("RECOMP_COMBINER_DUMP");
                    left = env ? atoi(env) : 0;
                }
                if (left > 0) {
                    left--;
                    fprintf(stderr, "[COMBINER] new shader (%d stages):\n%s\n[COMBINER] end\n",
                            st->num_stages, hlsl);
                }
            }
            e->used = 1;
            e->st = *st;
            e->shader = shader_make(hlsl, 0, "ps_combiner");
#if defined(__ANDROID__)
            vk.last_comb = e;
            ++s_comb_builds;
#endif
            return e->shader;
        }
        if (!memcmp(&e->st, st, sizeof *st)) {
#if defined(__ANDROID__)
            vk.last_comb = e;
#endif
            return e->shader;
        }
    }
    /* Full: reuse the home slot. A title has a few dozen of these. */
    slot = h % COMB_SLOTS;
    vk.combs[slot].used = 0;
    return combiner_shader();
}

/* ── Pipelines ─────────────────────────────────────────────────────────── */

static VkBlendFactor blend_factor(DWORD b)
{
    switch (b) {
    case D3DBLEND_ZERO:             return VK_BLEND_FACTOR_ZERO;
    case D3DBLEND_ONE:              return VK_BLEND_FACTOR_ONE;
    case D3DBLEND_SRCCOLOR:         return VK_BLEND_FACTOR_SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR:      return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case D3DBLEND_SRCALPHA:         return VK_BLEND_FACTOR_SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA:      return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case D3DBLEND_DESTALPHA:        return VK_BLEND_FACTOR_DST_ALPHA;
    case D3DBLEND_INVDESTALPHA:     return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case D3DBLEND_DESTCOLOR:        return VK_BLEND_FACTOR_DST_COLOR;
    case D3DBLEND_INVDESTCOLOR:     return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case D3DBLEND_SRCALPHASAT:      return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case D3DBLEND_CONSTANTCOLOR:    return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case D3DBLEND_INVCONSTANTCOLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case D3DBLEND_CONSTANTALPHA:    return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case D3DBLEND_INVCONSTANTALPHA: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:                        return VK_BLEND_FACTOR_ONE;
    }
}

/* The alpha half of a factor: the colour-named ones read alpha there. */
static VkBlendFactor blend_factor_alpha(DWORD b)
{
    switch (b) {
    case D3DBLEND_SRCALPHASAT: return VK_BLEND_FACTOR_ONE;
    default:                   return blend_factor(b);
    }
}

static VkBlendOp blend_op(DWORD op)
{
    switch (op) {
    case 2:  return VK_BLEND_OP_SUBTRACT;
    case 3:  return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4:  return VK_BLEND_OP_MIN;
    case 5:  return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_op(DWORD f)
{
    switch (f) {
    case D3DCMP_NEVER:        return VK_COMPARE_OP_NEVER;
    case D3DCMP_LESS:         return VK_COMPARE_OP_LESS;
    case D3DCMP_EQUAL:        return VK_COMPARE_OP_EQUAL;
    case D3DCMP_LESSEQUAL:    return VK_COMPARE_OP_LESS_OR_EQUAL;
    case D3DCMP_GREATER:      return VK_COMPARE_OP_GREATER;
    case D3DCMP_NOTEQUAL:     return VK_COMPARE_OP_NOT_EQUAL;
    case D3DCMP_GREATEREQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default:                  return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(DWORD op)
{
    switch (op) {
    case 2:  return VK_STENCIL_OP_ZERO;
    case 3:  return VK_STENCIL_OP_REPLACE;
    case 4:  return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5:  return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6:  return VK_STENCIL_OP_INVERT;
    case 7:  return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8:  return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static VkPipeline pipeline_make_impl123(const PipeKey *k)
{
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState att;
    VkVertexInputBindingDescription bind;
    VkVertexInputAttributeDescription attr[16];
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    uint32_t n = 0, a;
    uint64_t t0;

    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vk.shaders[k->vs - 1];
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = vk.shaders[k->ps - 1];
    st[1].pName = "main";

    memset(&bind, 0, sizeof bind);
    memset(attr, 0, sizeof attr);
    bind.inputRate = k->instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
    if (k->layout == 0) {
        bind.stride = 28;
        attr[0].location = 0; attr[0].format = VK_FORMAT_R32G32B32A32_SFLOAT; attr[0].offset = 0;
        attr[1].location = 1; attr[1].format = s_fixed_color_rgba133 ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;      attr[1].offset = 16;
        attr[2].location = 2; attr[2].format = VK_FORMAT_R32G32_SFLOAT;       attr[2].offset = 20;
        n = 3;
    } else {
        bind.stride = (uint32_t)k->layout * 16;
        for (a = 0; a < k->layout; a++) {
            attr[a].location = a;
            attr[a].format = VK_FORMAT_R32G32B32A32_SFLOAT;
            attr[a].offset = a * 16;
        }
        n = k->layout;
    }
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &bind;
    vi.vertexAttributeDescriptionCount = n;
    vi.pVertexAttributeDescriptions = attr;

    ia.topology = (VkPrimitiveTopology)k->topology;
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    ds.depthTestEnable = k->ztest;
    ds.depthWriteEnable = k->ztest && k->zwrite;
    ds.depthCompareOp = compare_op(k->zfunc);
    ds.stencilTestEnable = k->stencil;
    ds.front.failOp = stencil_op(k->sfail);
    ds.front.depthFailOp = stencil_op(k->szfail);
    ds.front.passOp = stencil_op(k->spass);
    ds.front.compareOp = compare_op(k->sfunc);
    ds.back = ds.front;

    memset(&att, 0, sizeof att);
    att.blendEnable = k->blend;
    att.srcColorBlendFactor = blend_factor(k->src);
    att.dstColorBlendFactor = blend_factor(k->dst);
    att.srcAlphaBlendFactor = blend_factor_alpha(k->src);
    att.dstAlphaBlendFactor = blend_factor_alpha(k->dst);
    att.colorBlendOp = att.alphaBlendOp = blend_op(k->op);
    /* D3DCOLORWRITEENABLE: red 1, green 2, blue 4, alpha 8 -- Vulkan's bits. */
    att.colorWriteMask = k->cw & 0xF;
    cb.attachmentCount = 1;
    cb.pAttachments = &att;
    dy.dynamicStateCount = sizeof dyn / sizeof dyn[0];
    dy.pDynamicStates = dyn;

    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = vk.pl;
    ci.renderPass = vk.pass;
    t0 = usec_now();
    if (vkCreateGraphicsPipelines(vk.dev, vk.pcache, 1, &ci, NULL, &pipe) != VK_SUCCESS) {
        static int told;
        if (told++ < 6)
            LOG("pipeline creation failed (vs %u ps %u)", k->vs, k->ps);
        return VK_NULL_HANDLE;
    }
    vk.pipes_us += usec_now() - t0;
    vk.pipes_made++;
    vk.pcache_new++;
    vk.pcache_last_new = GetTickCount64();
    return pipe;
}
static VkPipeline pipeline_make(const PipeKey *k)
{
    unsigned token=dj_trace(DJ_PIPELINE);
    VkPipeline result=pipeline_make_impl123(k);
    dj_trace_end(token);return result;
}


static VkPipeline pipeline_get(const PipeKey *k)
{
    DJ_SCOPE22(DJ_LOOKUP22);
    uint32_t h = 2166136261u, i;
    const uint8_t *b = (const uint8_t *)k;

#if defined(__ANDROID__)
    /* Adjacent draws commonly keep the same complete pipeline key. Avoid
     * hashing/probing it again; the exact comparison includes every field.
     * This only caches lookup, never bindings, fences or command-buffer state. */
    if (render_fast_enabled() && vk.last_pipe && vk.last_pipe->used
            && !memcmp(&vk.last_pipe->key, k, sizeof *k))
        return vk.last_pipe->pipe;
#endif
    for (i = 0; i < sizeof *k; i++)
        h = (h ^ b[i]) * 16777619u;
    for (i = 0; i < PIPE_SLOTS; i++) {
        PipeEntry *e = &vk.pipes[(h + i) % PIPE_SLOTS];
        if (!e->used) {
            e->used = 1;
            e->key = *k;
            e->pipe = pipeline_make(k);
            if(e->pipe)warm_note_pipe144(k);
#if defined(__ANDROID__)
            if (render_fast_enabled()) vk.last_pipe = e;
#endif
            return e->pipe;
        }
        if (!memcmp(&e->key, k, sizeof *k)) {
#if defined(__ANDROID__)
            if (render_fast_enabled()) vk.last_pipe = e;
#endif
            return e->pipe;
        }
    }
    return VK_NULL_HANDLE;
}

#include "d3d8_vk_warm144.h"

/* ── The cache on disk ─────────────────────────────────────────────────── */

/* The folder and seed, and the pipeline cache with what an earlier run saved
 * in it. With no folder the pipeline cache still exists, for this run only. */
static void cache_open(void)
{
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VkPhysicalDeviceProperties props;
    const char *env = getenv("RECOMP_SHADER_CACHE");
    const char *dir = env ? env : s_cache_dir;
    unsigned spv = 0, rev = 0;
    uint64_t seed;
    void *data = NULL;
    size_t size = 0;
    static const char tag[] = "d3d8_vk spirv: hlsl, io mapping, offsets, auto locations, "
                              "b0 t8 s16, performance, main";

    if (!strcmp(dir, "0") || !strcmp(dir, "off"))
        dir = "";
    shaderc_get_spv_version(&spv, &rev);
    seed = vkc_hash64(tag, sizeof tag, VKC_HASH_SEED);
    seed = vkc_hash64(&spv, sizeof spv, vkc_hash64(&rev, sizeof rev, seed));
    seed ^= SHADER_CACHE_VERSION;
    if (*dir && !vkc_open(dir, seed))
        LOG("the shader cache folder %s cannot be used; shaders are compiled every run", dir);

    vkGetPhysicalDeviceProperties(vk.phys, &props);
    memset(&vk.pcache_dev, 0, sizeof vk.pcache_dev);
    vk.pcache_dev.vendor_id = props.vendorID;
    vk.pcache_dev.device_id = props.deviceID;
    vk.pcache_dev.driver_version = props.driverVersion;
    memcpy(vk.pcache_dev.uuid, props.pipelineCacheUUID, 16);
    data = vkc_pipeline_load(&vk.pcache_dev, &size);
    vk.pcache_hash = data ? vkc_hash64(data, size, VKC_HASH_SEED) : 0;
    ci.initialDataSize = size;
    ci.pInitialData = data;
    if (vkCreatePipelineCache(vk.dev, &ci, NULL, &vk.pcache) != VK_SUCCESS) {
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        if (vkCreatePipelineCache(vk.dev, &ci, NULL, &vk.pcache) != VK_SUCCESS)
            vk.pcache = VK_NULL_HANDLE;
        size = 0;
    }
    free(data);
    if (vkc_enabled())
        LOG("shader cache in %s (pipeline cache %s, %zu bytes)", dir,
            size ? "loaded" : "empty", size);
}

/* Write the pipeline cache when it has grown. Returns 1 when written. */
static int cache_save(const char *why)
{
    size_t size = 0;
    void *data;
    uint64_t t0 = usec_now(), h;
    int ok = 0;

    if (!vk.pcache || !vk.pcache_new || !vkc_enabled())
        return 0;
    vk.pcache_new = 0;
    if (vkGetPipelineCacheData(vk.dev, vk.pcache, &size, NULL) != VK_SUCCESS || !size)
        return 0;
    data = malloc(size);
    if (!data)
        return 0;
    if (vkGetPipelineCacheData(vk.dev, vk.pcache, &size, data) != VK_SUCCESS) {
        free(data);
        return 0;
    }
    h = vkc_hash64(data, size, VKC_HASH_SEED);
    if (h == vk.pcache_hash) {
        free(data);
        return 0;
    }
    ok = vkc_pipeline_store(&vk.pcache_dev, data, size);
    if (ok)
        vk.pcache_hash = h;
    free(data);
    LOG("pipeline cache %s (%s): %zu bytes in %.1f ms", ok ? "written" : "not written", why, size,
        (double)(usec_now() - t0) / 1000.0);
    return ok;
}

static void cache_save_at_exit(void)
{
    if (vk.ready) {
        warm_save144();
        cache_save("exit");
    }
}

/* At present: once no pipeline has been made for a few seconds, the ones made
 * before are written, so a run that is killed keeps them too. */
static void cache_tick(ULONGLONG now)
{
#if defined(__ANDROID__)
    /* The fight-step signal can momentarily expire on long hitches. Wait for
     * uninterrupted inactivity before calling into the driver and filesystem. */
    static CacheIdleGate35 cache_gate35;
    static int cache_gate_logged35;
    if(!cache_gate_logged35){cache_gate_logged35=1;LOG("[CACHE35] pipeline cache writes wait for 8 s of continuous non-combat");}
    if(!cache_idle_ready35(&cache_gate35,now,defjam_android_combat_active(),8000))return;
#endif
    if(now-vk.pcache_last_new>=3000)warm_save144();
    if (vk.pcache_new && now - vk.pcache_last_new >= 3000)
        cache_save("idle");
}

/* The cost of shaders and pipelines so far, when it changed. */
static void cache_perf_line(void)
{
    uint32_t n = vk.spv_hits + vk.spv_misses + vk.spv_reused + vk.pipes_made;
    if (n == vk.perf_printed)
        return;
    vk.perf_printed = n;
    fprintf(stderr, "  [VKCACHE] shaders: %u from cache (%.1f ms), %u compiled (%.1f ms), %u reused; "
                    "pipelines: %u made (%.1f ms)\n",
            vk.spv_hits, (double)vk.spv_load_us / 1000.0, vk.spv_misses,
            (double)vk.spv_compile_us / 1000.0, vk.spv_reused, vk.pipes_made, (double)vk.pipes_us / 1000.0);
}

/* ── Texture formats ───────────────────────────────────────────────────── */

static uint32_t compressed_bytes(D3DFORMAT fmt, uint32_t w, uint32_t h)
{
    uint32_t bb = d3d8_format_dxt_block_bytes((uint32_t)fmt);
    return bb ? ((w + 3) / 4) * ((h + 3) / 4) * bb : 0;
}

/* The linear format that holds the same texels as a swizzled one. */
static uint32_t linear_twin(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: return 0x13;     /* L8 */
    case 0x01: return 0x1B;     /* AL8 */
    case 0x02: return 0x10;     /* A1R5G5B5 */
    case 0x03: return 0x1C;     /* X1R5G5B5 */
    case 0x04: return 0x1D;     /* A4R4G4B4 */
    case 0x05: return 0x11;     /* R5G6B5 */
    case 0x06: return 0x12;     /* A8R8G8B8 */
    case 0x07: return 0x1E;     /* X8R8G8B8 */
    case 0x19: return 0x1F;     /* A8 */
    case 0x1A: return 0x20;     /* A8L8 */
    case 0x38: return 0x3D;     /* R5G5B5A1 */
    case 0x39: return 0x3E;     /* R4G4B4A4 */
    case 0x3A: return 0x3F;     /* A8B8G8R8 */
    case 0x3B: return 0x40;     /* B8G8R8A8 */
    case 0x3C: return 0x41;     /* R8G8B8A8 */
    default:   return fmt;
    }
}

static uint32_t expand(uint32_t v, uint32_t bits) { return d3d8_expand_channel(v, bits); }

/* One row of a linear format as A8R8G8B8 dwords. The values are what the
 * Direct3D 11 backend's sampler returns after its per-format fix-ups: alpha
 * only reads (1, 1, 1, a), luminance (l, l, l, 1), and so on -- so the pixel
 * shaders' alpha_only word is always 0 here. Returns 0 for an unknown format. */
static int row_to_argb(uint32_t fmt, const uint8_t *p, uint32_t w, uint32_t *out)
{
    uint32_t x, t;
    const uint16_t *p16 = (const uint16_t *)p;
    const uint32_t *p32 = (const uint32_t *)p;

    switch (fmt) {
    case 0x12: memcpy(out, p, (size_t)w * 4); return 1;
    case 0x1E: for (x = 0; x < w; x++) out[x] = p32[x] | 0xFF000000u; return 1;
    case 0x3F:
        for (x = 0; x < w; x++) {
            t = p32[x];
            out[x] = (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
        }
        return 1;
    case 0x40:
        for (x = 0; x < w; x++) {
            t = p32[x];
            out[x] = ((t & 0xFFu) << 24) | (((t >> 8) & 0xFFu) << 16)
                   | (((t >> 16) & 0xFFu) << 8) | ((t >> 24) & 0xFFu);
        }
        return 1;
    case 0x41: for (x = 0; x < w; x++) { t = p32[x]; out[x] = ((t & 0xFFu) << 24) | (t >> 8); } return 1;
    case 0x10:
    case 0x1C:
        for (x = 0; x < w; x++) {
            t = p16[x];
            out[x] = ((fmt == 0x1C || (t & 0x8000u)) ? 0xFF000000u : 0u)
                   | (expand((t >> 10) & 0x1F, 5) << 16) | (expand((t >> 5) & 0x1F, 5) << 8)
                   | expand(t & 0x1F, 5);
        }
        return 1;
    case 0x11:
        for (x = 0; x < w; x++) {
            t = p16[x];
            out[x] = 0xFF000000u | (expand((t >> 11) & 0x1F, 5) << 16)
                   | (expand((t >> 5) & 0x3F, 6) << 8) | expand(t & 0x1F, 5);
        }
        return 1;
    case 0x1D:
        for (x = 0; x < w; x++) {
            t = p16[x];
            out[x] = (expand((t >> 12) & 0xF, 4) << 24) | (expand((t >> 8) & 0xF, 4) << 16)
                   | (expand((t >> 4) & 0xF, 4) << 8) | expand(t & 0xF, 4);
        }
        return 1;
    case 0x3D:                                      /* R5G5B5A1 */
        for (x = 0; x < w; x++) {
            t = p16[x];
            out[x] = ((t & 1u) ? 0xFF000000u : 0u) | (expand((t >> 11) & 0x1F, 5) << 16)
                   | (expand((t >> 6) & 0x1F, 5) << 8) | expand((t >> 1) & 0x1F, 5);
        }
        return 1;
    case 0x3E:                                      /* R4G4B4A4 */
        for (x = 0; x < w; x++) {
            t = p16[x];
            out[x] = (expand(t & 0xF, 4) << 24) | (expand((t >> 12) & 0xF, 4) << 16)
                   | (expand((t >> 8) & 0xF, 4) << 8) | expand((t >> 4) & 0xF, 4);
        }
        return 1;
    case 0x13: for (x = 0; x < w; x++) { t = p[x]; out[x] = 0xFF000000u | (t << 16) | (t << 8) | t; } return 1;
    case 0x1F: for (x = 0; x < w; x++) out[x] = ((uint32_t)p[x] << 24) | 0x00FFFFFFu; return 1;
    case 0x1B: for (x = 0; x < w; x++) { t = p[x]; out[x] = (t << 24) | (t << 16) | (t << 8) | t; } return 1;
    case 0x20:
        for (x = 0; x < w; x++) {
            t = p16[x] & 0xFF;
            out[x] = ((uint32_t)(p16[x] >> 8) << 24) | (t << 16) | (t << 8) | t;
        }
        return 1;
    case 0x24:
    case 0x25: {                                    /* YUY2, UYVY: BT.601 */
        uint32_t yoff = (fmt == 0x24) ? 0u : 1u;
        for (x = 0; x < w; x++) {
            const uint8_t *g = p + (size_t)(x & ~1u) * 2;
            int c  = (int)g[(x & 1u) ? 2 + yoff : yoff] - 16;
            int cu = (int)g[1 - yoff] - 128;
            int cv = (int)g[3 - yoff] - 128;
            int r = (298 * c + 409 * cv + 128) >> 8;
            int gg = (298 * c - 100 * cu - 208 * cv + 128) >> 8;
            int b = (298 * c + 516 * cu + 128) >> 8;
            r = r < 0 ? 0 : r > 255 ? 255 : r;
            gg = gg < 0 ? 0 : gg > 255 ? 255 : gg;
            b = b < 0 ? 0 : b > 255 ? 255 : b;
            out[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)b;
        }
        return 1;
    }
    default:
        return 0;
    }
}

/* The title's bytes as R8G8B8A8, w*h*4 bytes at dst.
 *
 * dst is the mapped staging ring, and on many drivers (RADV on the Steam Deck
 * among them) host-visible coherent memory is write-combined: writes are fast
 * and every read is an uncached trip to memory. The conversion reads what it
 * has just written, so it is done in ordinary memory and dst only receives the
 * finished image. Converting in place there took long enough per 640x480 movie
 * frame that the push-buffer executor fell behind the title, which then waited
 * for its fences: the intro movies ran at about ten frames a second and
 * stopped presenting for seconds at a time. */
static int tex_to_rgba_in(const VkTex *t, uint8_t *dst);

static int tex_to_rgba(const VkTex *t, uint8_t *dst)
{
    size_t bytes = (size_t)t->width * t->height * 4;
    uint8_t *work;
    int ok;

#if defined(__ANDROID__)
    if((t->format==0x24 || t->format==0x25) && t->sys && t->width && !(t->width&1u)
       && t->pitch>=t->width*2u){
        for(uint32_t row=0;row<t->height;row++)
            dj_video_row(t->sys+(size_t)row*t->pitch,NULL,(uint32_t*)dst+(size_t)row*t->width,t->width,t->format==0x25);
        return 1;
    }
#endif
    /* Linear A8R8G8B8 (the texture packs' format, and movie frames): swap red and blue
     * straight into the destination. The general path below builds the image in a side
     * buffer, reorders it byte by byte and copies it again, which took 15 to 25 ms for a
     * 2048 x 2048 replacement on a Steam Deck. */
    if ((uint32_t)t->format == 0x12 && t->sys && t->width && t->pitch >= t->width * 4) {
        uint32_t x, y;
        for (y = 0; y < t->height; y++) {
            const uint8_t *s = t->sys + (size_t)y * t->pitch;
            uint32_t *d = (uint32_t *)(dst + (size_t)y * t->width * 4);
            for (x = 0; x < t->width; x++) {
                uint32_t c;
                memcpy(&c, s + (size_t)x * 4, 4);
                d[x] = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
            }
        }
        return 1;
    }
    work = malloc(bytes ? bytes : 1);

    if (!work)
        return tex_to_rgba_in(t, dst);
    ok = tex_to_rgba_in(t, work);
    if (ok)
        memcpy(dst, work, bytes);
    free(work);
    return ok;
}

static int tex_to_rgba_in(const VkTex *t, uint8_t *dst)
{
    uint32_t fmt = (uint32_t)t->format, w = t->width, h = t->height, x, y;
    uint32_t *argb = (uint32_t *)dst;       /* converted in place, then reordered */
    const uint8_t *src = t->sys;
    uint8_t *lin = NULL;

    if (d3d8_format_dxt_block_bytes(fmt)) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                if (!d3d8_dxt_decode_texel(src, fmt, x, y, w, &argb[(size_t)y * w + x]))
                    argb[(size_t)y * w + x] = 0;
    } else {
        uint32_t bpp = t->pitch / (w ? w : 1);
        if (d3d8_format_is_swizzled(fmt)) {
            lin = malloc((size_t)t->pitch * h);
            if (!lin)
                return 0;
            xbox_unswizzle_rect(lin, src, w, h, bpp);
            src = lin;
            fmt = linear_twin(fmt);
        }
        for (y = 0; y < h; y++) {
            if (!row_to_argb(fmt, src + (size_t)y * t->pitch, w, argb + (size_t)y * w)) {
                static uint32_t told;
                if (told++ < 8)
                    LOG("texture format 0x%02X is not converted; drawn white", (unsigned)t->format);
                memset(dst, 0xFF, (size_t)w * h * 4);
                break;
            }
        }
        free(lin);
    }
    /* A8R8G8B8 dwords are B,G,R,A in memory; the image wants R,G,B,A. */
    for (y = 0; y < w * h; y++) {
        uint32_t c = argb[y];
        dst[y * 4 + 0] = (uint8_t)(c >> 16);
        dst[y * 4 + 1] = (uint8_t)(c >> 8);
        dst[y * 4 + 2] = (uint8_t)c;
        dst[y * 4 + 3] = (uint8_t)(c >> 24);
    }
    return 1;
}

/* One level of the title's bytes as R8G8B8A8: tex_to_rgba on a shallow copy that has that level's shape. */
static int convert_level(const VkTex *t, UINT level, uint8_t *dst)
{
    VkTex v = *t;
    v.width = t->width >> level ? t->width >> level : 1;
    v.height = t->height >> level ? t->height >> level : 1;
    v.sys = level ? t->lvl[level] : t->sys;
    v.pitch = level ? t->lvl_pitch[level] : t->pitch;
    return tex_to_rgba(&v, dst);
}

/* ── IDirect3DTexture8 ─────────────────────────────────────────────────── */

static HRESULT __stdcall tex_QueryInterface(IDirect3DTexture8 *s, const IID *iid, void **pp)
{ (void)s; (void)iid; (void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall tex_AddRef(IDirect3DTexture8 *s)
{ return (ULONG)++((VkTex *)s)->ref; }
static ULONG __stdcall tex_Release(IDirect3DTexture8 *s)
{
    VkTex *t = (VkTex *)s;
    LONG r = --t->ref;
    if (r <= 0) {
        int i;
        for (i = 0; i < STAGES; i++)
            if (vk.tex[i] == t)
                vk.tex[i] = NULL;
        retire(t->img, t->mem, t->view);
        free(t->sys);
        for (i = 1; i < (int)t->levels; i++)
            free(t->lvl[i]);
        free(t);
    }
    return (ULONG)(r < 0 ? 0 : r);
}
static HRESULT __stdcall tex_GetDevice(IDirect3DTexture8 *s, IDirect3DDevice8 **pp)
{ (void)s; *pp = &g_device; return D3D_OK; }
static DWORD __stdcall tex_SetPriority(IDirect3DTexture8 *s, DWORD p) { (void)s; (void)p; return 0; }
static DWORD __stdcall tex_GetPriority(IDirect3DTexture8 *s) { (void)s; return 0; }
static void  __stdcall tex_PreLoad(IDirect3DTexture8 *s) { (void)s; }
static DWORD __stdcall tex_GetType(IDirect3DTexture8 *s) { (void)s; return 0; }
static DWORD __stdcall tex_GetLevelCount(IDirect3DTexture8 *s) { return ((VkTex *)s)->levels; }
static HRESULT __stdcall tex_GetLevelDesc(IDirect3DTexture8 *s, UINT lvl, D3DSURFACE_DESC *d)
{
    VkTex *t = (VkTex *)s;
    if (!d || lvl >= t->levels) return D3DERR_INVALIDCALL;
    memset(d, 0, sizeof *d);
    d->Format = t->format;
    d->Width = t->width >> lvl ? t->width >> lvl : 1;
    d->Height = t->height >> lvl ? t->height >> lvl : 1;
    return D3D_OK;
}
static HRESULT __stdcall tex_GetSurfaceLevel(IDirect3DTexture8 *s, UINT lvl, IDirect3DSurface8 **pp)
{ (void)s; (void)lvl; if (pp) *pp = NULL; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall tex_LockRect(IDirect3DTexture8 *s, UINT lvl, D3DLOCKED_RECT *lr,
                                      const RECT *r, DWORD flags)
{
    VkTex *t = (VkTex *)s;
    (void)r; (void)flags;
    if (!lr || lvl >= t->levels || !t->sys) return D3DERR_INVALIDCALL;
    lr->Pitch = (INT)(lvl ? t->lvl_pitch[lvl] : t->pitch);
    lr->pBits = lvl ? t->lvl[lvl] : t->sys;
    return D3D_OK;
}

/* Copy one level of what the title wrote into the image. Every level of an image stays in
 * SHADER_READ_ONLY between uploads, so a level is rewritten from that state. */
static int upload_level_impl123(VkTex *t, UINT level, VkDeviceSize at)
{
    VkBufferImageCopy region;
    uint32_t lw = t->width >> level ? t->width >> level : 1, lh = t->height >> level ? t->height >> level : 1;

    image_layout_levels(vk.cmd_up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, level, 1);
    memset(&region, 0, sizeof region);
    region.bufferOffset = at;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = level;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = lw;
    region.imageExtent.height = lh;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(vk.cmd_up, vk.stage.buf, t->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    image_layout_levels(vk.cmd_up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, level, 1);
    return 1;
}
#if defined(__ANDROID__)
static void movie_write7(int restore){
    if(!movie_ready7())return;
    const uint32_t *cur=movie7.rgba[movie7.slot],*prev=movie7.rgba[movie7.slot^1];
    uint32_t *dst=(uint32_t*)(vk.stage.map+movie7.at);
    if(!restore){
        movie7.started=GetTickCount64();
        movie7.phase=1;
        movie7.steps=dj_movie_steps13();
    }else{
        ++movie7.phase;
        /* Bound work on slow devices and always finish on the decoded frame. */
        if(GetTickCount64()-movie7.started>=23 || !dj_pose_allowed())movie7.phase=movie7.steps;
    }
    if(movie7.phase>=movie7.steps)memcpy(dst,cur,sizeof movie7.rgba[0]);
    else dj_mix13(prev,cur,dst,DJ_MOVIE_W*DJ_MOVIE_H,movie7.phase*4/movie7.steps);
    if(restore){
        VkTex texture={0};texture.width=DJ_MOVIE_W;texture.height=DJ_MOVIE_H;
        texture.img=movie7.image;
        upload_level_impl123(&texture,0,movie7.at);
    }
}
static void movie_capture7(VkTex *t,VkDeviceSize at){
    if(t->width!=DJ_MOVIE_W || t->height!=DJ_MOVIE_H || !t->sys ||
       t->pitch<DJ_MOVIE_W*2 || (t->format!=0x24 && t->format!=0x25))return;
    if(!dj_movie_note()){movie7.last_ms=0;movie7.ready=0;return;}
    uint64_t now=GetTickCount64();
    unsigned next=movie7.slot^1;
    if(!poses.enabled){movie7.ready=0;movie7.last_ms=0;return;}
    movie7.ready=poses.enabled && movie7.last_ms && movie7.frame+1==vk.frame && movie7.format==(unsigned)t->format &&
        now-movie7.last_ms<=65 && dj_shot13(movie7.rgba[next],movie7.rgba[movie7.slot]);
    movie7.bound=0;movie7.frame=vk.frame;movie7.slot=next;movie7.at=at;
    movie7.last_ms=now;movie7.image=t->img;movie7.format=(unsigned)t->format;
}
#endif
static int upload_level(VkTex *t, UINT level, VkDeviceSize at)
{
    unsigned token=dj_trace(DJ_TEXTURE);
    int result=upload_level_impl123(t,level,at);
    dj_trace_end(token);return result;
}


/* Convert what the title wrote and copy it into the image. An image a draw
 * already sampled this frame is replaced, not rewritten: the uploads of a
 * frame all run before its draws, so rewriting it would change those draws
 * too. That is a movie drawn twice in a frame, or a cache slot reused. A
 * replaced image gets every level the title had written back, from its copies. */
static HRESULT __stdcall tex_UnlockRect(IDirect3DTexture8 *s, UINT lvl)
{
    VkTex *t = (VkTex *)s;
    uint32_t lw, lh, other;
    VkDeviceSize bytes, at;

    if (lvl >= t->levels)
        return D3DERR_INVALIDCALL;
    lw = t->width >> lvl ? t->width >> lvl : 1;
    lh = t->height >> lvl ? t->height >> lvl : 1;
    bytes = (VkDeviceSize)lw * lh * 4;
    if (!vk.ready)
        return D3DERR_INVALIDCALL;
    frame_begin();
    if (bytes > vk.stage.size)
        return D3DERR_INVALIDCALL;
    at = ring_take(&vk.stage, bytes, 4);
    uint8_t *converted=vk.stage.map+at;
#if defined(__ANDROID__)
    if(!lvl && t->width==DJ_MOVIE_W && t->height==DJ_MOVIE_H &&
       (t->format==0x24 || t->format==0x25) && t->sys && t->pitch>=DJ_MOVIE_W*2){
        movie7.ready=0;
        if(poses.enabled)converted=(uint8_t*)movie7.rgba[movie7.slot^1];
    }
#endif
    if (!convert_level(t, lvl, converted))
        return D3DERR_INVALIDCALL;
    if(converted!=vk.stage.map+at)memcpy(vk.stage.map+at,converted,(size_t)bytes);
    if (!t->img || t->used_frame == vk.frame) {
        retire(t->img, t->mem, t->view);
        t->img = VK_NULL_HANDLE;
        if (!image_make_levels(t->width, t->height, t->levels, VK_FORMAT_R8G8B8A8_UNORM,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT, &t->img, &t->mem, &t->view))
            return D3DERR_INVALIDCALL;
        image_layout_levels(vk.cmd_up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, t->levels);
        t->used_frame = 0;
        /* A stage that holds this texture must pick up the new view. */
        vk.bound_set = VK_NULL_HANDLE;
        upload_level(t, lvl, at);
        for (other = 0; other < t->levels; other++) {
            uint32_t ow = t->width >> other ? t->width >> other : 1, oh = t->height >> other ? t->height >> other : 1;
            VkDeviceSize ob = (VkDeviceSize)ow * oh * 4, oat;
            if (other == lvl || !(t->have & (1u << other)) || ob > vk.stage.size)
                continue;
            oat = ring_take(&vk.stage, ob, 4);
            if (convert_level(t, other, vk.stage.map + oat))
                upload_level(t, other, oat);
        }
    } else {
        upload_level(t, lvl, at);
    }
#if defined(__ANDROID__)
    if(!lvl)movie_capture7(t,at);
#endif
    t->have |= 1u << lvl;
    return D3D_OK;
}

static const IDirect3DTexture8Vtbl g_tex_vtbl = {
    tex_QueryInterface, tex_AddRef, tex_Release,
    tex_GetDevice, tex_SetPriority, tex_GetPriority, tex_PreLoad, tex_GetType,
    tex_GetLevelCount,
    tex_GetLevelDesc, tex_GetSurfaceLevel, tex_LockRect, tex_UnlockRect,
};

/* ── The back buffer, for captures ─────────────────────────────────────── */

static HRESULT __stdcall sf_QueryInterface(IDirect3DSurface8 *s, const IID *iid, void **pp)
{ (void)s; (void)iid; (void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall sf_AddRef(IDirect3DSurface8 *s) { return (ULONG)++((VkBackSurface *)s)->ref; }
static ULONG __stdcall sf_Release(IDirect3DSurface8 *s)
{
    VkBackSurface *b = (VkBackSurface *)s;
    LONG r = --b->ref;
    if (r <= 0) { free(b->pixels); free(b); }
    return (ULONG)(r < 0 ? 0 : r);
}
static HRESULT __stdcall sf_GetDevice(IDirect3DSurface8 *s, IDirect3DDevice8 **pp)
{ (void)s; *pp = &g_device; return D3D_OK; }
static HRESULT __stdcall sf_GetDesc(IDirect3DSurface8 *s, D3DSURFACE_DESC *d)
{
    (void)s;
    if (!d) return D3DERR_INVALIDCALL;
    memset(d, 0, sizeof *d);
    d->Format = D3DFMT_A8R8G8B8; d->Width = vk.tw; d->Height = vk.th;
    return D3D_OK;
}

/* The target as it stands, R,G,B,A a pixel, at the render scale: what has
 * been drawn so far this frame is submitted and copied back. */
static HRESULT __stdcall sf_LockRect(IDirect3DSurface8 *s, D3DLOCKED_RECT *lr, const RECT *r, DWORD f)
{
    VkBackSurface *b = (VkBackSurface *)s;
    VkBufferImageCopy region;
    size_t bytes = (size_t)vk.tw * vk.th * 4;

    (void)r; (void)f;
    if (!lr || !vk.ready || bytes > vk.readback.size)
        return D3DERR_INVALIDCALL;
    frame_begin();
    pass_end();
    image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&region, 0, sizeof region);
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = vk.tw;
    region.imageExtent.height = vk.th;
    region.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(vk.cmd, vk.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vk.readback.buf, 1, &region);
    image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    frame_submit();
    if (!b->pixels)
        b->pixels = malloc(bytes);
    if (!b->pixels)
        return D3DERR_INVALIDCALL;
    ring_invalidate(&vk.readback);
    memcpy(b->pixels, vk.readback.map, bytes);
    lr->Pitch = (INT)(vk.tw * 4);
    lr->pBits = b->pixels;
    return D3D_OK;
}
static HRESULT __stdcall sf_UnlockRect(IDirect3DSurface8 *s) { (void)s; return D3D_OK; }

/* ── Asynchronous read-back (d3d8_readback.h) ──────────────────────────── */

/* The same copy as sf_LockRect, into a buffer of the slot's own, recorded in
 * the frame's command buffer and left to complete with the frame's own
 * submission. A slot is free, in flight, or held: handed out by poll until
 * the next poll or begin. `after` is the queued serial before recording this copy;
 * completion must pass it, not merely a stale count of finished submissions. */
enum { RB_FREE, RB_FLIGHT, RB_HELD };
static struct {
    Ring     buf;
    int      state;
    uint64_t after, seq, tag;
} s_rb[D3D8_READBACK_SLOTS];
static uint64_t s_rb_seq;
static int      s_rb_broken;        /* a slot's buffer could not be made: unsupported from then on */

static void rb_release_held(void)
{
    int i;
    for (i = 0; i < D3D8_READBACK_SLOTS; i++)
        if (s_rb[i].state == RB_HELD)
            s_rb[i].state = RB_FREE;
}

int d3d8_readback_begin(uint64_t tag)
{
    VkBufferImageCopy region;
    VkDeviceSize bytes = (VkDeviceSize)vk.tw * vk.th * 4;
    int i, slot = -1;

    if (!vk.ready || s_rb_broken)
        return -1;
    rb_release_held();
    for (i = 0; i < D3D8_READBACK_SLOTS && slot < 0; i++)
        if (s_rb[i].state == RB_FREE)
            slot = i;
    if (slot < 0)
        return 0;
    if (!s_rb[slot].buf.map && !ring_make_ex(&s_rb[slot].buf, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) {
        s_rb_broken = 1;
        return -1;
    }
    frame_begin();
    pass_end();
    image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&region, 0, sizeof region);
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = vk.tw;
    region.imageExtent.height = vk.th;
    region.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(vk.cmd, vk.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           s_rb[slot].buf.buf, 1, &region);
    image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    s_rb[slot].state = RB_FLIGHT;
    s_rb[slot].after = g_submits_queued;
    s_rb[slot].seq = ++s_rb_seq;
    s_rb[slot].tag = tag;
    return 1;
}

int d3d8_readback_poll(D3D8Readback *out)
{
    int i, best = -1;

    rb_release_held();
    frame_poll_completed();
    for (i = 0; i < D3D8_READBACK_SLOTS; i++)
        if (s_rb[i].state == RB_FLIGHT && (best < 0 || s_rb[i].seq < s_rb[best].seq))
            best = i;
    /* Copies finish in the order they were recorded: when the oldest has
     * not, none has. */
    if (best < 0 || g_submits_done <= s_rb[best].after || !out)
        return 0;
    s_rb[best].state = RB_HELD;
    ring_invalidate(&s_rb[best].buf);
    out->pixels = s_rb[best].buf.map;
    out->pitch = (int)(vk.tw * 4);
    out->width = vk.tw;
    out->height = vk.th;
    out->bgra = 0;
    out->tag = s_rb[best].tag;
    return 1;
}

void d3d8_readback_reset(void)
{
    int i, flight = 0;

    for (i = 0; i < D3D8_READBACK_SLOTS; i++)
        if (s_rb[i].state == RB_FLIGHT && g_submits_done <= s_rb[i].after)
            flight = 1;
    /* A copy still in the open command buffer names its buffer: finish it
     * before the buffer goes. */
    if (flight)
        frame_submit();
    for (i = 0; i < D3D8_READBACK_SLOTS; i++) {
        if (s_rb[i].buf.buf)
            vkDestroyBuffer(vk.dev, s_rb[i].buf.buf, NULL);
        if (s_rb[i].buf.mem)
            vkFreeMemory(vk.dev, s_rb[i].buf.mem, NULL);
        memset(&s_rb[i], 0, sizeof s_rb[i]);
    }
    s_rb_broken = 0;
}

static const IDirect3DSurface8Vtbl g_sf_vtbl = {
    sf_QueryInterface, sf_AddRef, sf_Release,
    sf_GetDevice, sf_GetDesc, sf_LockRect, sf_UnlockRect,
};

/* ── Drawing ───────────────────────────────────────────────────────────── */

static VkSampler sampler_get(DWORD au, DWORD av, DWORD mag, DWORD min, DWORD mip)
{
    static const VkSamplerAddressMode modes[4] = {
        VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
    };
    /* D3DTADDRESS: 1 wrap, 2 mirror, 3 clamp, 4 border; unset reads as wrap. */
    uint32_t u = (au >= 1 && au <= 4) ? au - 1 : 0, v = (av >= 1 && av <= 4) ? av - 1 : 0;
    uint32_t g = (mag == 1) ? 0 : 1, n = (min == 1) ? 0 : 1;
    /* D3DTEXF: 0 none, 1 point, 2 linear. Only a texture with a mip chain has more than level 0. */
    uint32_t m = (mip == 1 || mip == 2) ? mip : 0;
    VkSampler *s = &vk.samplers[u][v][g][n][m];

    if (!*s) {
        VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        ci.magFilter = g ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        ci.minFilter = n ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        ci.mipmapMode = m == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.maxLod = m ? VK_LOD_CLAMP_NONE : 0.0f;
        if(g&&n&&m&&s_anisotropy144>1&&s_anisotropy_max144>1.f){
            ci.anisotropyEnable=VK_TRUE;
            ci.maxAnisotropy=(float)s_anisotropy144<s_anisotropy_max144?(float)s_anisotropy144:s_anisotropy_max144;
        }
        ci.addressModeU = modes[u];
        ci.addressModeV = modes[v];
        ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VKC(vkCreateSampler(vk.dev, &ci, NULL, s));
    }
    return *s;
}

static void color_to_float(DWORD argb, float out[4])
{
    out[0] = ((argb >> 16) & 0xFF) / 255.0f;
    out[1] = ((argb >> 8) & 0xFF) / 255.0f;
    out[2] = (argb & 0xFF) / 255.0f;
    out[3] = ((argb >> 24) & 0xFF) / 255.0f;
}

/* The pixel shaders' constants for this draw, into the ring. */
static uint32_t ps_constants(void)
{
    DJ_SCOPE22(DJ_UNIFORM22);
    NV2APSConstants c;
    const NV2ACombinerState *st = d3d8_combiners_nv2a_state();
    VkDeviceSize at;
    int i;

#if defined(__ANDROID__)
    D3D8PSKey146 key146;
    d3d8_ps_key146(&key146,st,vk.rs[D3DRS_ALPHAREF],vk.rs[D3DRS_ALPHAFUNC],vk.rs[D3DRS_ALPHATESTENABLE]);
    ++s_ps_checks146;
    if(render_fast_enabled()&&s_ps_key_valid146&&s_ps_uniform.valid&&
            !memcmp(&s_ps_key146,&key146,sizeof key146)){
        ++s_ps_early146;++s_uniform_reuses;s_uniform_bytes_saved+=sizeof c;
        return s_ps_uniform.offset;
    }
    MaterialSlot *material=render_fast_enabled()?&material_slots[material_slot(&key146)]:NULL;
    if(material && material->generation==frame_generation && frame_generation &&
       !memcmp(&material->key,&key146,sizeof key146)){
        ++s_uniform_reuses;s_uniform_bytes_saved+=sizeof c;
        return material->offset;
    }
#endif
    memset(&c, 0, sizeof c);
    if (st) {
        for (i = 0; i < NV2A_MAX_COMBINER_STAGES; i++) {
            color_to_float(st->c0[i], c.c0[i]);
            color_to_float(st->c1[i], c.c1[i]);
        }
        color_to_float(st->final_c0, c.final_c0);
        color_to_float(st->final_c1, c.final_c1);
    }
    c.alpha_ref = (float)(vk.rs[D3DRS_ALPHAREF] & 0xFF) / 255.0f;
    c.alpha_func = vk.rs[D3DRS_ALPHAFUNC];
    c.alpha_test_enable = vk.rs[D3DRS_ALPHATESTENABLE] ? 1 : 0;
#if defined(__ANDROID__)
    s_ps_key146=key146;s_ps_key_valid146=1;
    if (render_fast_enabled() && d3d8_uniform_same(&s_ps_uniform, &c, sizeof c)) {
        ++s_uniform_reuses;
        s_uniform_bytes_saved += sizeof c;
        return s_ps_uniform.offset;
    }
#endif
    at = ring_take(&vk.ubo, sizeof c, vk.ubo_align);
    do { unsigned upload22=dj_fine22(DJ_UPLOAD22); memcpy(vk.ubo.map + at, &c, sizeof c); dj_trace_end(upload22); } while(0);
#if defined(__ANDROID__)
    if(material){
        material->key=key146;material->generation=frame_generation;material->offset=(uint32_t)at;
    }
    d3d8_uniform_remember(&s_ps_uniform, &c, sizeof c, (uint32_t)at);
    s_ps_key146=key146;s_ps_key_valid146=1;
    ++s_uniform_copies;
#endif
    return (uint32_t)at;
}

static uint32_t frame_constants(float zscale, const float texscale[2])
{
    DJ_SCOPE22(DJ_UNIFORM22);
    float f[8];
    VkDeviceSize at;

    /* Widescreen placement (d3d8_SetDrawPlacement): clip x becomes x * kx + bx, as the
     * epilogue computes x * Screen.x - TexScale.w; TexScale.z keeps point sprites square
     * on a widened target. All 1 (and bx 0) otherwise. */
    f[0] = 2.0f * s_place_kx / (float)vk.lw;
    f[1] = 2.0f / (float)vk.lh;
    f[2] = zscale;
    f[3] = vk.points ? vk.point_size : 0.0f;
    f[4] = texscale ? texscale[0] : 1.0f;
    f[5] = texscale ? texscale[1] : 1.0f;
    f[6] = d3d8_GetCanvasScaleY() / d3d8_GetCanvasScaleX();
    f[7] = s_place_kx - s_place_bx;
#if defined(__ANDROID__)
    if (render_fast_enabled() && d3d8_uniform_same(&s_frame_uniform, f, sizeof f)) {
        ++s_uniform_reuses;
        s_uniform_bytes_saved += sizeof f;
        return s_frame_uniform.offset;
    }
#endif
    at = ring_take(&vk.ubo, sizeof f, vk.ubo_align);
    do { unsigned upload22=dj_fine22(DJ_UPLOAD22); memcpy(vk.ubo.map + at, f, sizeof f); dj_trace_end(upload22); } while(0);
#if defined(__ANDROID__)
    d3d8_uniform_remember(&s_frame_uniform, f, sizeof f, (uint32_t)at);
    ++s_uniform_copies;
#endif
    return (uint32_t)at;
}

/* Everything but the vertex data: pipeline, descriptor set, dynamic state.
 * The caller has taken its ring space already and is inside the pass. */
static int bind_draw(uint32_t vs, uint8_t layout, uint8_t instanced, VkPrimitiveTopology topo)
{
    DJ_SCOPE22(DJ_RECORD22);
    PipeKey k;
    VkPipeline pipe;
    VkImageView views[STAGES];
    VkSampler samplers[STAGES];
    uint32_t ps = combiner_shader();
    int i, same = vk.bound_set != VK_NULL_HANDLE;

    if (!ps)
        ps = (vk.tex[0] && vk.tex[0]->img) ? vk.ps_tex : vk.ps_notex;
    if (!vs || !ps)
        return 0;

    memset(&k, 0, sizeof k);
    k.vs = vs; k.ps = ps; k.layout = layout; k.instanced = instanced; k.topology = (uint8_t)topo;
    k.blend = vk.rs[D3DRS_ALPHABLENDENABLE] ? 1 : 0;
    if (k.blend) {
        k.src = (uint8_t)vk.rs[D3DRS_SRCBLEND];
        k.dst = (uint8_t)vk.rs[D3DRS_DESTBLEND];
        k.op = (uint8_t)vk.rs[D3DRS_BLENDOP];
    }
    k.cw = (uint8_t)(vk.rs[D3DRS_COLORWRITEENABLE] & 0xF);
    k.ztest = vk.rs[D3DRS_ZENABLE] ? 1 : 0;
    if (k.ztest) {
        k.zfunc = (uint8_t)vk.rs[D3DRS_ZFUNC];
        k.zwrite = vk.rs[D3DRS_ZWRITEENABLE] ? 1 : 0;
    }
    k.stencil = vk.rs[D3DRS_STENCILENABLE] ? 1 : 0;
    if (k.stencil) {
        k.sfunc = (uint8_t)vk.rs[D3DRS_STENCILFUNC];
        k.sfail = (uint8_t)vk.rs[D3DRS_STENCILFAIL];
        k.szfail = (uint8_t)vk.rs[D3DRS_STENCILZFAIL];
        k.spass = (uint8_t)vk.rs[D3DRS_STENCILPASS];
    }
    pipe = pipeline_get(&k);
    if (!pipe)
        return 0;
    if (pipe != vk.bound_pipe) {
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vk.bound_pipe = pipe;
    }

    for (i = 0; i < STAGES; i++) {
        VkTex *t = vk.tex[i];
        if (t && t->img) {
            views[i] = t->view;
            t->used_frame = vk.frame;
#if defined(__ANDROID__)
            if(movie7.frame==vk.frame && movie7.image==t->img)movie7.bound=1;
#endif
        } else {
            views[i] = vk.dummy_view;
        }
        if(!vk.stage_sampler[i])
            vk.stage_sampler[i]=sampler_get(vk.tss[i][13],vk.tss[i][14],vk.tss[i][16],vk.tss[i][17],vk.tss[i][18]);
        samplers[i]=vk.stage_sampler[i];
        if (views[i] != vk.set_views[i] || samplers[i] != vk.set_samplers[i])
            same = 0;
    }
#if defined(__ANDROID__)
    FrameSetEntry *cached=NULL;
    if(!same){
        cached=frame_set_slot(views,samplers);
        if(cached&&cached->set){
            vk.bound_set=cached->set;
            memcpy(vk.set_views,views,sizeof views);memcpy(vk.set_samplers,samplers,sizeof samplers);
            same=1;
        }
    }
#endif
    if (!same) {
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        VkWriteDescriptorSet w[3 + 2 * STAGES];
        VkDescriptorBufferInfo bi[3];
        VkDescriptorImageInfo ii[2 * STAGES];
        VkDescriptorSet set;
        static const VkDeviceSize range[3] = { sizeof(NV2APSConstants), 192 * 16, 32 };

        ai.descriptorPool = vk.dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &vk.dsl;
        if (vkAllocateDescriptorSets(vk.dev, &ai, &set) != VK_SUCCESS)
            return 0;                       /* pool spent: this draw is dropped */
        memset(w, 0, sizeof w);
        memset(ii, 0, sizeof ii);
        for (i = 0; i < 3; i++) {
            bi[i].buffer = vk.ubo.buf;
            bi[i].offset = 0;
            bi[i].range = range[i];
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].dstBinding = (uint32_t)i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            w[i].pBufferInfo = &bi[i];
        }
        for (i = 0; i < STAGES; i++) {
            VkWriteDescriptorSet *wi = &w[3 + i], *ws = &w[3 + STAGES + i];
            ii[i].imageView = views[i];
            ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            wi->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wi->dstSet = set;
            wi->dstBinding = 8 + (uint32_t)i;
            wi->descriptorCount = 1;
            wi->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            wi->pImageInfo = &ii[i];
            ii[STAGES + i].sampler = samplers[i];
            ws->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            ws->dstSet = set;
            ws->dstBinding = 16 + (uint32_t)i;
            ws->descriptorCount = 1;
            ws->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            ws->pImageInfo = &ii[STAGES + i];
            vk.set_views[i] = views[i];
            vk.set_samplers[i] = samplers[i];
        }
        vkUpdateDescriptorSets(vk.dev, 3 + 2 * STAGES, w, 0, NULL);
        vk.bound_set = set;
#if defined(__ANDROID__)
        if(cached){memcpy(cached->views,views,sizeof views);memcpy(cached->samplers,samplers,sizeof samplers);cached->set=set;}
#endif
    }
#if defined(__ANDROID__)
    uint32_t stencil_values[3]={vk.rs[D3DRS_STENCILREF]&255u,
        vk.rs[D3DRS_STENCILMASK]&255u,vk.rs[D3DRS_STENCILWRITEMASK]&255u};
    unsigned changed=d3d8_draw_state_changes(&s_draw_state,(uint64_t)(uintptr_t)vk.bound_set,
        vk.dyn_off,vk.blend_color,k.stencil,stencil_values);
    unsigned wanted=k.stencil?31u:3u;
    ++s_draw_checks;
    s_state_commands += k.stencil ? 5u : 2u;
    s_state_skipped += __builtin_popcount(wanted & ~changed);
    if(changed&DRAW_BIND_SET)
#endif
    vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.pl, 0, 1,
                            &vk.bound_set, 3, vk.dyn_off);

    if (vk.scissor_dirty) {
        VkRect2D sc;
        if (vk.scissor[2] && vk.scissor[3]) {
            float sx = d3d8_GetCanvasScaleX(), sy = d3d8_GetCanvasScaleY();
            uint32_t x0 = (uint32_t)(vk.scissor[0] * sx + 0.5f), y0 = (uint32_t)(vk.scissor[1] * sy + 0.5f);
            uint32_t x1 = (uint32_t)((vk.scissor[0] + vk.scissor[2]) * sx + 0.5f);
            uint32_t y1 = (uint32_t)((vk.scissor[1] + vk.scissor[3]) * sy + 0.5f);
            if (x1 > vk.tw) x1 = vk.tw;
            if (y1 > vk.th) y1 = vk.th;
            if (x0 > x1) x0 = x1;
            if (y0 > y1) y0 = y1;
            sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
            sc.extent.width = x1 - x0; sc.extent.height = y1 - y0;
        } else {
            sc.offset.x = sc.offset.y = 0;
            sc.extent.width = vk.tw; sc.extent.height = vk.th;
        }
        // Compare the final, scaled rectangle. Multiple guest clips can
        // round to the same pixels. Never reuse across render passes.
        if (!vk.emitted_scissor_valid ||
            memcmp(&sc, &vk.emitted_scissor, sizeof sc) != 0) {
            vkCmdSetScissor(vk.cmd, 0, 1, &sc);
            vk.emitted_scissor = sc;
            vk.emitted_scissor_valid = 1;
        }
        vk.scissor_dirty = 0;
    }
#if defined(__ANDROID__)
    if(changed&DRAW_BLEND)vkCmdSetBlendConstants(vk.cmd,vk.blend_color);
    if(changed&DRAW_STENCIL_REF)vkCmdSetStencilReference(vk.cmd,VK_STENCIL_FACE_FRONT_AND_BACK,stencil_values[0]);
    if(changed&DRAW_STENCIL_COMPARE)vkCmdSetStencilCompareMask(vk.cmd,VK_STENCIL_FACE_FRONT_AND_BACK,stencil_values[1]);
    if(changed&DRAW_STENCIL_WRITE)vkCmdSetStencilWriteMask(vk.cmd,VK_STENCIL_FACE_FRONT_AND_BACK,stencil_values[2]);
#else
    vkCmdSetBlendConstants(vk.cmd, vk.blend_color);
    if (k.stencil) {
        vkCmdSetStencilReference(vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, vk.rs[D3DRS_STENCILREF] & 0xFF);
        vkCmdSetStencilCompareMask(vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, vk.rs[D3DRS_STENCILMASK] & 0xFF);
        vkCmdSetStencilWriteMask(vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, vk.rs[D3DRS_STENCILWRITEMASK] & 0xFF);
    }
#endif
    return 1;
}

void d3d8_SetScissorRect(UINT x, UINT y, UINT w, UINT h)
{
    if (vk.scissor[0] == x && vk.scissor[1] == y && vk.scissor[2] == w && vk.scissor[3] == h)
        return;
    vk.scissor[0] = x; vk.scissor[1] = y; vk.scissor[2] = w; vk.scissor[3] = h;
    vk.scissor_dirty = 1;
}

void d3d8_SetBlendColor(DWORD argb)
{
    color_to_float(argb, vk.blend_color);
}

void d3d8_SetDrawPlacement(float kx, float bx) { s_place_kx = kx; s_place_bx = bx; }
void d3d8_GetDrawPlacement(float *kx, float *bx) { *kx = s_place_kx; *bx = s_place_bx; }
/* The blurred side fill is Direct3D 11 only so far: Vulkan presents with a blit.
 * Beside a centred picture the canvas stays black here. */
void d3d8_RequestSideFill(void) { }

void d3d8_Nv2aPointMode(int on, float fixed_size)
{
    vk.points = on;
    vk.point_size = fixed_size;
}

/* A point sprite without a geometry stage: each point is an instance, drawn
 * as a four-vertex strip whose corner comes from the vertex number. The
 * square is the size the program wrote (or SET_POINT_SIZE) in the title's
 * pixels, with the sprite's 0..1 coordinates on stage 3, as the Direct3D 11
 * backend's geometry shader makes it. */
static char *points_variant(const char *hlsl)
{
    static const char sig[] = "VS_OUT main(VS_IN i) {";
    static const char ret[] = "    return o;\n}";
    static const char tail[] =
        "    {\n"
        "        float sz = o.psize > 0.0 ? o.psize : Screen.w;\n"
        "        float2 c = float2((float)(vid & 1u), (float)((vid >> 1) & 1u));\n"
        "        if (sz <= 0.0 || o.pos.w <= 0.0) {\n"
        "            o.pos = float4(0.0, 0.0, -1.0, 1.0);\n"
        "        } else {\n"
        "            float2 h = 0.5 * sz * Screen.xy * o.pos.w * float2(TexScale.z, 1.0);\n"
        "            o.pos.x += (c.x * 2.0 - 1.0) * h.x;\n"
        "            o.pos.y -= (c.y * 2.0 - 1.0) * h.y;\n"
        "            o.tex3 = float3(c, 0);\n"
        "        }\n"
        "    }\n";
    const char *a = strstr(hlsl, sig), *b = a ? strstr(a, ret) : NULL;
    size_t n;
    char *out;

    if (!a || !b)
        return NULL;
    n = strlen(hlsl) + sizeof tail + 64;
    out = malloc(n);
    if (!out)
        return NULL;
    snprintf(out, n, "%.*sVS_OUT main(VS_IN i, uint vid : SV_VertexID) {%.*s%s%s",
             (int)(a - hlsl), hlsl, (int)(b - (a + sizeof sig - 1)), a + sizeof sig - 1, tail, b);
    return out;
}

static int popcount16(uint32_t m)
{
    int n = 0;
    for (; m; m &= m - 1)
        n++;
    return n;
}

#if defined(__ANDROID__)
/* Exact program-key index. Rebuilt only when entries are created/replaced.
 * 512 slots for at most 256 programs; no heap, no per-draw table walk. */
static uint16_t s_prog_index24[512];
static unsigned s_prog_index_count24;
static int s_prog_index_dirty24=1;
static uint64_t s_prog_index_probes24,s_prog_index_lookups24,s_prog_index_rebuild24;
static int program_index_enabled24(void){
    static int on24=-1;
    if(on24<0){const char *e=getenv("DEFJAM_PROG_INDEX24");on24=!e||strcmp(e,"0");}
    return on24;
}
static unsigned program_bucket24(uint32_t hash,int points){
    uint32_t h=hash^((uint32_t)points*0x9e3779b9u);h^=h>>16;h*=0x85ebca6bu;h^=h>>13;return h&511u;
}
static void program_reindex24(void){
    memset(s_prog_index24,0,sizeof s_prog_index24);
    for(unsigned i=0;i<vk.prog_n;i++){
        unsigned h=program_bucket24(vk.progs[i].hash,vk.progs[i].points);
        for(unsigned n=0;n<512;n++){unsigned at=(h+n)&511u;if(!s_prog_index24[at]){s_prog_index24[at]=(uint16_t)(i+1);break;}}
    }
    s_prog_index_count24=vk.prog_n;s_prog_index_dirty24=0;++s_prog_index_rebuild24;
}
#endif
static ProgEntry *prog_find(uint32_t hash, int points)
{
    int i;
#if defined(__ANDROID__)
    ++s_prog_checks146;
    if(render_fast_enabled()&&s_prog_recent146&&
            (s_prog_recent146->shader||s_prog_recent146->failed)&&
            s_prog_recent146->hash==hash&&s_prog_recent146->points==points){
        ++s_prog_hits146;return s_prog_recent146;
    }
#endif
#if defined(__ANDROID__)
    if(render_fast_enabled() && program_index_enabled24()){
        ++s_prog_index_lookups24;
        if(s_prog_index_dirty24||s_prog_index_count24!=vk.prog_n)program_reindex24();
        unsigned h=program_bucket24(hash,points);
        for(unsigned n=0;n<512;n++){
            ++s_prog_index_probes24;unsigned slot=s_prog_index24[(h+n)&511u];if(!slot)return NULL;
            ProgEntry *e=&vk.progs[slot-1];
            if(e->hash==hash&&e->points==points){s_prog_recent146=e;return e;}
        }return NULL;
    }
#endif
    for (i = 0; i < vk.prog_n; i++)
        if (vk.progs[i].hash == hash && vk.progs[i].points == points){
#if defined(__ANDROID__)
            s_prog_recent146=&vk.progs[i];
#endif
            return &vk.progs[i];
        }
    return NULL;
}

/* Returns 1 if drawn, 0 if the program is not cached and hlsl was NULL (call
 * again with it), -1 if this program cannot be drawn here (fall back). */
int d3d8_Nv2aProgramDraw(uint32_t hash, const char *hlsl, uint32_t used,
                         const float *consts, uint32_t consts_version,
                         float zscale, const float texscale[2],
                         const float *verts, uint32_t nverts,
                         const uint16_t *idx, uint32_t nidx)
{
    ProgEntry *e;
    int points = vk.points, nattr = popcount16(used ? used : 1);
    VkDeviceSize stride = (VkDeviceSize)nattr * 16, vat, iat = 0;
    VkPrimitiveTopology topo;

    if (!vk.ready || !verts || !idx || !nverts || nidx < (points ? 1u : 3u))
        return vk.ready ? 1 : -1;
    e = prog_find(hash, points);
    if (!e) {
        char *alt = NULL;
        if (!hlsl)
            return 0;
        if (vk.prog_n < PROG_SLOTS) {
            e = &vk.progs[vk.prog_n++];
        } else {
            int j, old = 0;
            for (j = 1; j < PROG_SLOTS; j++)
                if (vk.progs[j].last < vk.progs[old].last)
                    old = j;
            e = &vk.progs[old];     /* its module stays; modules are not reclaimed */
        }
#if defined(__ANDROID__)
        s_prog_index_dirty24=1;
#endif
        memset(e, 0, sizeof *e);
        e->hash = hash;
        e->used = used;
        e->points = points;
        if (points)
            alt = points_variant(hlsl);
        e->shader = (points && !alt) ? 0 : shader_make(alt ? alt : hlsl, 1, "nv2a_vsh");
        free(alt);
        e->failed = !e->shader;
        if (!e->failed) {
            static unsigned compiled;
            if (compiled++ < 8 || (compiled & (compiled - 1)) == 0)
                LOG("compiled vertex program %08X (%d inputs%s) (#%u)", hash, nattr,
                    points ? ", points" : "", compiled);
        }
    }
#if defined(__ANDROID__)
    s_prog_recent146=e;
#endif
    if (e->failed)
        return points ? 1 : -1;     /* points cannot fall back: skip them */
    e->last = ++vk.prog_tick;

    /* All ring space first: a full ring flushes the frame, which would end
     * the pass under a bound pipeline. */
    draw_reserve(stride * (points ? nidx : nverts), points ? 0 : (VkDeviceSize)nidx * 2,
                 192 * 16 + sizeof(NV2APSConstants) + 32 + 3 * vk.ubo_align);
    if (points) {
        uint32_t i;
        vat = ring_take(&vk.vtx, stride * nidx, 16);
        unsigned gatherUpload=dj_fine22(DJ_UPLOAD22);
        for (i = 0; i < nidx; i++)
            memcpy(vk.vtx.map + vat + stride * i,
                   (const uint8_t *)verts + stride * (idx[i] < nverts ? idx[i] : 0), stride);
        dj_trace_end(gatherUpload);
        topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    } else {
        vat = ring_take(&vk.vtx, stride * nverts, 16);
        do { unsigned upload22=dj_fine22(DJ_UPLOAD22); memcpy(vk.vtx.map + vat, verts, stride * nverts); dj_trace_end(upload22); } while(0);
        iat = ring_take(&vk.idx, (VkDeviceSize)nidx * 2, 2);
        do { unsigned upload22=dj_fine22(DJ_UPLOAD22); memcpy(vk.idx.map + iat, idx, (size_t)nidx * 2); dj_trace_end(upload22); } while(0);
        topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
    if (!vk.consts_frame_valid || consts_version != vk.consts_version) {
        VkDeviceSize at = ring_take(&vk.ubo, 192 * 16, vk.ubo_align);
        do { unsigned upload22=dj_fine22(DJ_UPLOAD22); memcpy(vk.ubo.map + at, consts, 192 * 16); dj_trace_end(upload22); } while(0);
        vk.consts_off = (uint32_t)at;
        vk.consts_version = consts_version;
        vk.consts_frame_valid = 1;
    }
    vk.dyn_off[0] = ps_constants();
    vk.dyn_off[2] = frame_constants(zscale, texscale);
    /* Any of those can have flushed, which forgets the constants' place. */
    if (!vk.consts_frame_valid) {
        VkDeviceSize at = ring_take(&vk.ubo, 192 * 16, vk.ubo_align);
        do { unsigned upload22=dj_fine22(DJ_UPLOAD22); memcpy(vk.ubo.map + at, consts, 192 * 16); dj_trace_end(upload22); } while(0);
        vk.consts_off = (uint32_t)at;
        vk.consts_frame_valid = 1;
    }
    vk.dyn_off[1] = vk.consts_off;

    pass_begin();
    if (!bind_draw(e->shader, (uint8_t)nattr, (uint8_t)points, topo))
        return 1;
    vkCmdBindVertexBuffers(vk.cmd, 0, 1, &vk.vtx.buf, &vat);
#if defined(__ANDROID__)
    if(poses.enabled)pose_capture(points?2:1,vat,iat,nidx,hash,nverts,consts);
#endif
    if (points) {
        vkCmdDraw(vk.cmd, 4, nidx, 0, 0);
    } else {
#if defined(__ANDROID__)
        /* The ring offset belongs to firstIndex. Binding the whole UINT16
         * ring once per command/pass preserves byte-exact addressing. */
        if(render_fast_enabled()){
        ++s_index_checks138;
        if(s_index_bound138!=vk.idx.buf){
            vkCmdBindIndexBuffer(vk.cmd,vk.idx.buf,0,VK_INDEX_TYPE_UINT16);
            s_index_bound138=vk.idx.buf;
        }else ++s_index_skips138;
        vkCmdDrawIndexed(vk.cmd,nidx,1,(uint32_t)(iat/2),0,0);
        }else{
            vkCmdBindIndexBuffer(vk.cmd,vk.idx.buf,iat,VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(vk.cmd,nidx,1,0,0,0);
            s_index_bound138=VK_NULL_HANDLE;
        }
#else
        vkCmdBindIndexBuffer(vk.cmd, vk.idx.buf, iat, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(vk.cmd, nidx, 1, 0, 0, 0);
#endif
    }
    return 1;
}

/* ── IDirect3DDevice8 ──────────────────────────────────────────────────── */

static HRESULT __stdcall dev_QueryInterface(IDirect3DDevice8 *s, const IID *iid, void **pp)
{ (void)s; (void)iid; (void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall dev_AddRef(IDirect3DDevice8 *s) { (void)s; return 1; }
static ULONG __stdcall dev_Release(IDirect3DDevice8 *s) { (void)s; return 0; }
static HRESULT __stdcall dev_GetDirect3D(IDirect3DDevice8 *s, IDirect3D8 **pp)
{ (void)s; (void)pp; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_GetDeviceCaps(IDirect3DDevice8 *s, void *c) { (void)s; (void)c; return D3D_OK; }
static HRESULT __stdcall dev_GetDisplayMode(IDirect3DDevice8 *s, void *m) { (void)s; (void)m; return D3D_OK; }
static HRESULT __stdcall dev_GetCreationParameters(IDirect3DDevice8 *s, void *p) { (void)s; (void)p; return D3D_OK; }
static HRESULT __stdcall dev_Reset(IDirect3DDevice8 *s, D3DPRESENT_PARAMETERS *pp)
{ (void)s; (void)pp; return D3D_OK; }

static void swapchain_make(void);
#if !defined(__ANDROID__)
static int s_surface_lost;
#endif
static unsigned s_lost_tick;
static void surface_rebuild(void);

/* Where the picture goes in a window of this size: all of it, or the largest
 * rectangle of the title's shape, centred. */
static void present_rect(uint32_t ww, uint32_t wh, VkOffset3D dst[2])
{
    uint32_t w = ww, h = wh;

    if (s_keep_aspect) {
        if ((uint64_t)ww * s_aspect_den > (uint64_t)wh * s_aspect_num)
            w = (uint32_t)((uint64_t)wh * s_aspect_num / s_aspect_den);
        else
            h = (uint32_t)((uint64_t)ww * s_aspect_den / s_aspect_num);
    }
    dst[0].x = (int32_t)((ww - w) / 2);
    dst[0].y = (int32_t)((wh - h) / 2);
    dst[0].z = 0;
    dst[1].x = dst[0].x + (int32_t)w;
    dst[1].y = dst[0].y + (int32_t)h;
    dst[1].z = 1;
}

/* The Direct3D 11 backend's gamma shader: each channel through the ramp. */
static const char s_gamma_vs[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1);\n"
    "}\n";
static const char s_gamma_ps[] =
    "Texture2D pixels : register(t0);\n"
    "cbuffer Gamma : register(b0) { float4 ramp[256]; };\n"
    "float4 main(float4 p : SV_Position) : SV_Target {\n"
    "    float4 c = pixels.Load(int3(p.xy, 0));\n"
    "    uint3 i = (uint3)(saturate(c.rgb) * 255 + 0.5);\n"
    "    return float4(ramp[i.r].r, ramp[i.g].g, ramp[i.b].b, c.a);\n"
    "}\n";

/* Spatial edge filter, before the game's gamma ramp. A bilinear sampler follows
 * the local luminance edge; low-contrast pixels keep their original value.
 * This is approximate AA, not multisampled geometry or temporal reconstruction. */
static const char s_fxaa_ps[] =
    "Texture2D pixels : register(t0);\n"
    "SamplerState linearClamp : register(s0);\n"
    "cbuffer Gamma : register(b0) { float4 ramp[256]; float4 options; };\n"
    "float luminance(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
    "float3 rgb(float2 uv) { return pixels.SampleLevel(linearClamp, uv, 0).rgb; }\n"
    "float4 main(float4 p : SV_Position) : SV_Target {\n"
    "    float2 texel = options.xy, uv = p.xy * texel;\n"
    "    float4 center = pixels.Load(int3(p.xy, 0));\n"
    "    float3 c = center.rgb;\n"
    "    float nw = luminance(rgb(uv + float2(-1,-1) * texel));\n"
    "    float ne = luminance(rgb(uv + float2( 1,-1) * texel));\n"
    "    float sw = luminance(rgb(uv + float2(-1, 1) * texel));\n"
    "    float se = luminance(rgb(uv + float2( 1, 1) * texel));\n"
    "    float mid = luminance(c);\n"
    "    float low = min(mid, min(min(nw,ne),min(sw,se)));\n"
    "    float high = max(mid, max(max(nw,ne),max(sw,se)));\n"
    "    if (high - low >= max(0.03125, high * 0.125)) {\n"
    "        float2 edge = float2(sw + se - nw - ne, nw + sw - ne - se);\n"
    "        float soften = max((nw + ne + sw + se) * 0.03125, 0.0078125);\n"
    "        edge = clamp(edge / (min(abs(edge.x), abs(edge.y)) + soften), -8.0, 8.0) * texel;\n"
    "        float3 inner = (rgb(uv - edge / 6.0) + rgb(uv + edge / 6.0)) * 0.5;\n"
    "        float3 outer = inner * 0.5 + (rgb(uv - edge * 0.5) + rgb(uv + edge * 0.5)) * 0.25;\n"
    "        float value = luminance(outer);\n"
    "        c = value < low || value > high ? inner : outer;\n"
    "    }\n"
    "    if (options.z > 0.5) {\n"
    "        uint3 i = (uint3)(saturate(c) * 255 + 0.5);\n"
    "        c = float3(ramp[i.r].r, ramp[i.g].g, ramp[i.b].b);\n"
    "    }\n"
    "    return float4(c, center.a);\n"
    "}\n";

/* Everything the gamma pass needs, made the first time a ramp is in force.
 * Returns 0 if it cannot be made; the window then shows the picture as drawn. */
static int gamma_make(void)
{
    static int tried;
    VkAttachmentDescription att;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub;
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    VkFramebufferCreateInfo fbci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    VkDescriptorSetLayoutBinding b[3];
    VkDescriptorSetLayoutCreateInfo dlci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize ps[3];
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkWriteDescriptorSet w[3];
    VkDescriptorBufferInfo bi;
    VkDescriptorImageInfo ii;
    VkDescriptorImageInfo sampler_info = {0};
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState catt;
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    uint32_t vs, fs;

    if (vk.gamma_pipe)
        return 1;
    if (tried)
        return 0;
    tried = 1;

    if (s_fxaa) {
        sampler_info.sampler = sampler_get(3, 3, 2, 2, 0);
        if (!sampler_info.sampler) {
            LOG("FXAA sampler unavailable; keeping the original presentation");
            return 0;
        }
    }
    const VkDeviceSize uniform_size = sizeof s_gamma + (s_fxaa ? 4 * sizeof(float) : 0);

    if (!image_make(vk.tw, vk.th, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &vk.final, &vk.final_mem, &vk.final_view)
            || !ring_make(&vk.gamma_ubo, uniform_size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT))
        return 0;
    memset(&att, 0, sizeof att);
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    memset(&sub, 0, sizeof sub);
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    VkSubpassDependency dep[2] = {{0}};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    /* The implicit final-layout transition alone does not make gamma/FXAA
     * attachment writes visible to the presentation blit. */
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    rpci.dependencyCount = 2; rpci.pDependencies = dep;
    if (vkCreateRenderPass(vk.dev, &rpci, NULL, &vk.gamma_pass) != VK_SUCCESS)
        return 0;
    fbci.renderPass = vk.gamma_pass;
    fbci.attachmentCount = 1;
    fbci.pAttachments = &vk.final_view;
    fbci.width = vk.tw;
    fbci.height = vk.th;
    fbci.layers = 1;
    if (vkCreateFramebuffer(vk.dev, &fbci, NULL, &vk.gamma_fb) != VK_SUCCESS)
        return 0;

    /* b0 at binding 0, t0 at binding 8, as shaderc is told to place them. */
    memset(b, 0, sizeof b);
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b[1].binding = 8;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    b[1].descriptorCount = 1;
    b[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b[2].binding = 16;
    b[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    b[2].descriptorCount = 1;
    b[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    dlci.bindingCount = s_fxaa ? 3 : 2;
    dlci.pBindings = b;
    if (vkCreateDescriptorSetLayout(vk.dev, &dlci, NULL, &vk.gamma_dsl) != VK_SUCCESS)
        return 0;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &vk.gamma_dsl;
    if (vkCreatePipelineLayout(vk.dev, &plci, NULL, &vk.gamma_pl) != VK_SUCCESS)
        return 0;
    ps[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; ps[0].descriptorCount = 1;
    ps[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;  ps[1].descriptorCount = 1;
    dpci.maxSets = 1;
    ps[2].type = VK_DESCRIPTOR_TYPE_SAMPLER; ps[2].descriptorCount = 1;
    dpci.poolSizeCount = s_fxaa ? 3 : 2;
    dpci.pPoolSizes = ps;
    if (vkCreateDescriptorPool(vk.dev, &dpci, NULL, &vk.gamma_pool) != VK_SUCCESS)
        return 0;
    ai.descriptorPool = vk.gamma_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &vk.gamma_dsl;
    if (vkAllocateDescriptorSets(vk.dev, &ai, &vk.gamma_set) != VK_SUCCESS)
        return 0;
    memset(w, 0, sizeof w);
    bi.buffer = vk.gamma_ubo.buf;
    bi.offset = 0;
    bi.range = uniform_size;
    memset(&ii, 0, sizeof ii);
    ii.imageView = vk.color_view;
    ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    w[0].sType = w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[0].dstSet = w[1].dstSet = vk.gamma_set;
    w[0].dstBinding = 0;
    w[0].descriptorCount = 1;
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w[0].pBufferInfo = &bi;
    w[1].dstBinding = 8;
    w[1].descriptorCount = 1;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w[1].pImageInfo = &ii;
    w[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[2].dstSet = vk.gamma_set;
    w[2].dstBinding = 16;
    w[2].descriptorCount = 1;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    w[2].pImageInfo = &sampler_info;
    vkUpdateDescriptorSets(vk.dev, s_fxaa ? 3 : 2, w, 0, NULL);

    vs = shader_make(s_gamma_vs, 1, "gamma_vs");
    fs = shader_make(s_fxaa ? s_fxaa_ps : s_gamma_ps, 0, s_fxaa ? "fxaa_gamma_ps" : "gamma_ps");
    if (!vs || !fs)
        return 0;
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vk.shaders[vs - 1];
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = vk.shaders[fs - 1];
    st[1].pName = "main";
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&catt, 0, sizeof catt);
    catt.colorWriteMask = 0xF;
    cb.attachmentCount = 1;
    cb.pAttachments = &catt;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = vk.gamma_pl;
    ci.renderPass = vk.gamma_pass;
    if (vkCreateGraphicsPipelines(vk.dev, vk.pcache, 1, &ci, NULL, &vk.gamma_pipe) != VK_SUCCESS) {
        vk.gamma_pipe = VK_NULL_HANDLE;
        LOG("the gamma pass could not be built; the window shows the picture without the ramp");
        return 0;
    }
    s_gamma_dirty = 1;
    LOG("presentation pass: %s", s_fxaa ? "FXAA + optional gamma" : "gamma ramp");
    return 1;
}

/* The picture through the ramp into vk.final, left ready to be copied from.
 * The main pass has ended; the colour target comes back as an attachment. */
static int gamma_draw(void)
{
    VkRenderPassBeginInfo rp = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    VkViewport vp;
    VkRect2D sc;

    if ((!s_gamma_on && !s_fxaa) || !gamma_make())
        return 0;
    if (s_gamma_dirty) {
        // The ramp buffer is shared and rarely changes. Finish submitted
        // readers before the CPU updates it; ordinary frames do not wait here.
        if (!frame_drain_pending()) return 0;
        memcpy(vk.gamma_ubo.map, s_gamma, sizeof s_gamma);
        if (s_fxaa) {
            const float options[4] = {1.0f / vk.tw, 1.0f / vk.th, s_gamma_on ? 1.0f : 0.0f, 0.0f};
            memcpy(vk.gamma_ubo.map + sizeof s_gamma, options, sizeof options);
        }
        s_gamma_dirty = 0;
    }
    image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    rp.renderPass = vk.gamma_pass;
    rp.framebuffer = vk.gamma_fb;
    rp.renderArea.extent.width = vk.tw;
    rp.renderArea.extent.height = vk.th;
    vkCmdBeginRenderPass(vk.cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    vp.x = vp.y = 0.0f;
    vp.width = (float)vk.tw; vp.height = (float)vk.th;
    vp.minDepth = 0.0f; vp.maxDepth = 1.0f;
    sc.offset.x = sc.offset.y = 0;
    sc.extent.width = vk.tw; sc.extent.height = vk.th;
    vkCmdSetViewport(vk.cmd, 0, 1, &vp);
    vkCmdSetScissor(vk.cmd, 0, 1, &sc);
    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.gamma_pipe);
    vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.gamma_pl, 0, 1,
                            &vk.gamma_set, 0, NULL);
    vkCmdDraw(vk.cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(vk.cmd);
    image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    return 1;
}

#include "d3d8_vk_post144.h"

/* RECOMP_PRESENT_PACING=1: every two seconds, how evenly frames were
 * finished -- the line and the arithmetic of the Direct3D 11 backend's
 * d3d8_present_trace_pacing, which the test tooling reads. Without a window
 * these are frames completed, not frames shown. */
static void trace_pacing(void)
{
    static int on = -1;
    static LARGE_INTEGER freq, last, window_start;
    static double ms[512], sorted[512];
    static unsigned n;
    LARGE_INTEGER now;

    if (on < 0) {
        const char *e = getenv("RECOMP_PRESENT_PACING");
        on = e && *e == '1';
        QueryPerformanceFrequency(&freq);
    }
    if (!on)
        return;
    QueryPerformanceCounter(&now);
    if (last.QuadPart && n < 512)
        ms[n++] = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
    last = now;
    if (!window_start.QuadPart)
        window_start = now;
    if (now.QuadPart - window_start.QuadPart >= 2 * freq.QuadPart && n) {
        double lo = ms[0], hi = ms[0], sum = 0, median;
        unsigned i, j, late = 0;
        for (i = 0; i < n; i++) {
            if (ms[i] < lo) lo = ms[i];
            if (ms[i] > hi) hi = ms[i];
            sum += ms[i];
            for (j = i; j > 0 && sorted[j - 1] > ms[i]; j--) sorted[j] = sorted[j - 1];
            sorted[j] = ms[i];
        }
        median = sorted[n / 2];
        for (i = 0; i < n; i++) if (ms[i] > median * 1.5) late++;
        fprintf(stderr, "[PACING] %u presents, interval %.2f / %.2f / %.2f ms (min/mean/max), "
                        "median %.2f, %u late, sync interval %d\n",
                n, lo, sum / n, hi, median, late, 0);
        n = 0;
        window_start = now;
    }
}

/* ── The host's overlay ────────────────────────────────────────────────── */

/* What the overlay draws into, per swap-chain image. Called with the device
 * idle (swapchain_make), so nothing here is still in use. The pass outlives a
 * rebuild that keeps the format (overlay_format). */
static void overlay_release(void)
{
    unsigned i;
    for (i = 0; i < 8; i++) {
        if (vk.ov_fb[i])   vkDestroyFramebuffer(vk.dev, vk.ov_fb[i], NULL);
        if (vk.ov_view[i]) vkDestroyImageView(vk.dev, vk.ov_view[i], NULL);
        vk.ov_fb[i] = VK_NULL_HANDLE;
        vk.ov_view[i] = VK_NULL_HANDLE;
    }
}

static void overlay_format(VkFormat format)
{
    if (vk.ov_pass && vk.ov_fmt != format) {
        vkDestroyRenderPass(vk.dev, vk.ov_pass, NULL);
        vk.ov_pass = VK_NULL_HANDLE;
    }
}

/* The pass and the framebuffer for this image, made the first time they are
 * wanted. Returns 0 when they cannot be made (the frame goes without). */
static int overlay_prepare(uint32_t image)
{
    VkAttachmentDescription att;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub;
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkFramebufferCreateInfo fbci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };

    if (!vk.ov_pass) {
        memset(&att, 0, sizeof att);
        att.format = vk.swap_fmt;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        memset(&sub, 0, sizeof sub);
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        rpci.attachmentCount = 1;
        rpci.pAttachments = &att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        if (vkCreateRenderPass(vk.dev, &rpci, NULL, &vk.ov_pass) != VK_SUCCESS) {
            vk.ov_pass = VK_NULL_HANDLE;
            LOG("the overlay's render pass could not be made; the window shows the picture alone");
            return 0;
        }
        vk.ov_fmt = vk.swap_fmt;
        vk.ov_gen++;
    }
    if (vk.ov_fb[image])
        return 1;
    vi.image = vk.swap_img[image];
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = vk.swap_fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(vk.dev, &vi, NULL, &vk.ov_view[image]) != VK_SUCCESS) {
        vk.ov_view[image] = VK_NULL_HANDLE;
        return 0;
    }
    fbci.renderPass = vk.ov_pass;
    fbci.attachmentCount = 1;
    fbci.pAttachments = &vk.ov_view[image];
    fbci.width = vk.swap_ext.width;
    fbci.height = vk.swap_ext.height;
    fbci.layers = 1;
    if (vkCreateFramebuffer(vk.dev, &fbci, NULL, &vk.ov_fb[image]) != VK_SUCCESS) {
        vk.ov_fb[image] = VK_NULL_HANDLE;
        return 0;
    }
    return 1;
}

/* Draw the host's overlay on the window's image, which is in transfer-destination
 * layout, and leave it ready to present. Returns 0 (image untouched) when there
 * is nothing to draw. */
static int overlay_draw(uint32_t image,int active)
{
    VkRenderPassBeginInfo rp = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    D3D8VkOverlayFrame f;

    if (!active || !overlay_prepare(image))
        return 0;
    image_layout(vk.cmd, vk.swap_img[image], VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    rp.renderPass = vk.ov_pass;
    rp.framebuffer = vk.ov_fb[image];
    rp.renderArea.extent = vk.swap_ext;
    vkCmdBeginRenderPass(vk.cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    memset(&f, 0, sizeof f);
    f.instance = vk.inst;
    f.physical_device = vk.phys;
    f.device = vk.dev;
    f.queue = vk.queue;
    f.queue_family = vk.qfam;
    f.command_buffer = vk.cmd;
    f.render_pass = vk.ov_pass;
    f.image_count = vk.swap_n;
    f.width = vk.swap_ext.width;
    f.height = vk.swap_ext.height;
    f.format = (int)vk.swap_fmt;
    f.generation = vk.ov_gen;
    s_overlay.draw(&f, s_overlay.user);
    vkCmdEndRenderPass(vk.cmd);            /* leaves the image presentable */
    return 1;
}

/* RECOMP_WINDOW_SHOT=<file.bmp>: write what the window shows, overlay and all,
 * once, after the overlay has been drawn RECOMP_WINDOW_SHOT_FRAME times (20). For checking a menu on a
 * machine where nobody can take a screenshot. Returns 1 when this frame's
 * commands carry the copy. */
static Ring     s_shot_ring;
static int      s_shot_pending, s_shot_done;
static unsigned s_shot_frames;

static int shot_record(uint32_t image)
{
    static const char *path;
    static int looked, after = 20;
    VkBufferImageCopy c;
    VkDeviceSize bytes = (VkDeviceSize)vk.swap_ext.width * vk.swap_ext.height * 4;

    if (!looked) {
        looked = 1;
        path = getenv("RECOMP_WINDOW_SHOT");
        if (path && !*path)
            path = NULL;
        if (getenv("RECOMP_WINDOW_SHOT_FRAME") && atoi(getenv("RECOMP_WINDOW_SHOT_FRAME")) > 0)
            after = atoi(getenv("RECOMP_WINDOW_SHOT_FRAME"));
    }
    if (!path || s_shot_done || (int)++s_shot_frames < after)
        return 0;
    if (s_shot_ring.size < bytes) {
        if (s_shot_ring.buf) {
            vkDestroyBuffer(vk.dev, s_shot_ring.buf, NULL);
            vkFreeMemory(vk.dev, s_shot_ring.mem, NULL);
        }
        if (!ring_make_ex(&s_shot_ring, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) {
            s_shot_done = 1;
            return 0;
        }
    }
    image_layout(vk.cmd, vk.swap_img[image], VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = vk.swap_ext.width;
    c.imageExtent.height = vk.swap_ext.height;
    c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(vk.cmd, vk.swap_img[image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           s_shot_ring.buf, 1, &c);
    image_layout(vk.cmd, vk.swap_img[image], VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    s_shot_pending = 1;
    return 1;
}

/* After the frame has finished: the copy is in the buffer. A 32-bit BMP,
 * top-down, which every image tool reads. */
static void shot_write(void)
{
    const char *path = getenv("RECOMP_WINDOW_SHOT");
    uint32_t w = vk.swap_ext.width, h = vk.swap_ext.height, x, y;
    uint32_t pixel_bytes = w * h * 4, head[13];
    uint8_t magic[2] = { 'B', 'M' };
    int swap = vk.swap_fmt == VK_FORMAT_R8G8B8A8_UNORM;
    FILE *f;

    s_shot_pending = 0;
    s_shot_done = 1;
    f = path ? fopen(path, "wb") : NULL;
    if (!f) {
        LOG("RECOMP_WINDOW_SHOT: cannot write %s", path ? path : "(nothing)");
        return;
    }
    ring_invalidate(&s_shot_ring);
    head[0] = 14 + 40 + pixel_bytes;            /* file size */
    head[1] = 0;
    head[2] = 14 + 40;                          /* pixel data offset */
    head[3] = 40;                               /* BITMAPINFOHEADER */
    head[4] = w;
    head[5] = (uint32_t)-(int32_t)h;            /* negative: top-down */
    head[6] = 1 | (32u << 16);                  /* planes, bits per pixel */
    head[7] = 0;                                /* BI_RGB */
    head[8] = pixel_bytes;
    head[9] = head[10] = 2835;
    head[11] = head[12] = 0;
    fwrite(magic, 1, 2, f);
    fwrite(head, 4, 13, f);
    for (y = 0; y < h; y++) {
        const uint8_t *row = s_shot_ring.map + (size_t)y * w * 4;
        if (!swap) {
            fwrite(row, 4, w, f);
        } else {
            for (x = 0; x < w; x++) {
                uint8_t px[4] = { row[x * 4 + 2], row[x * 4 + 1], row[x * 4], row[x * 4 + 3] };
                fwrite(px, 1, 4, f);
            }
        }
    }
    fclose(f);
    LOG("window picture written to %s (%ux%u)", path, w, h);
}

/* DEFJAM_MALI_SYNC_20261023: transfer writes require a memory dependency,
 * even in one command buffer. Keep both async frame contexts and all caches. */
static void present_clear_and_blit(uint32_t image, VkImage from, const VkImageBlit *blit)
{
    VkClearColorValue black = {{0}};
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    /* A full destination overwrite requires neither a black clear nor a
     * clear-to-blit dependency. Retain both when letterboxing. */
    if(blit->dstOffsets[0].x==0 && blit->dstOffsets[0].y==0 &&
       blit->dstOffsets[1].x==(int32_t)vk.swap_ext.width &&
       blit->dstOffsets[1].y==(int32_t)vk.swap_ext.height){
        vkCmdBlitImage(vk.cmd,from,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            vk.swap_img[image],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,blit,
            s_linear?VK_FILTER_LINEAR:VK_FILTER_NEAREST);
        return;
    }
    black.float32[3] = 1.0f;
    vkCmdClearColorImage(vk.cmd, vk.swap_img[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        &black, 1, &range);
    /* Clear and blit overlap. Without this WAW dependency, black may win. */
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = vk.swap_img[image];
    barrier.subresourceRange = range;
    vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    vkCmdBlitImage(vk.cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   vk.swap_img[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, blit,
                   s_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}


static HRESULT __stdcall dev_Present(IDirect3DDevice8 *s, const RECT *src, const RECT *dst,
                                     HWND wnd, void *dirty)
{
    uint32_t image = 0;
    VkResult r;
    int have = 0, shot = 0;
    uint64_t measured_present_ns=0;

    (void)s; (void)src; (void)dst; (void)wnd; (void)dirty;
    if (!vk.ready)
        return D3DERR_INVALIDCALL;
    {
        /* The line the Direct3D 11 backend prints every two seconds; the
         * unattended-run tooling reads the frame rate from it. */
        static uint32_t frames;
        static ULONGLONG last;
        ULONGLONG now = GetTickCount64();
        frames++;
        if (!last)
            last = now;
        if (now - last >= 2000) {
            LARGE_INTEGER qf;
            s_present_fps = (float)((double)frames * 1000.0 / (double)(now - last));
            QueryPerformanceFrequency(&qf);
            fprintf(stderr, "  [D3D] %.1fs: %u present (%.1f fps)\n", (double)(now - last) / 1000.0,
                    frames, (double)frames * 1000.0 / (double)(now - last));
            fprintf(stderr, "  [VKPERF] a frame is %.2f ms: GPU fence %.2f, acquire %.2f, present %.2f\n",
                        (double)(now - last) / frames,
                        (double)g_fence_wait_ticks * 1000.0 / (double)qf.QuadPart / frames,
                        (double)g_acquire_ticks * 1000.0 / (double)qf.QuadPart / frames,
                        (double)g_present_ticks * 1000.0 / (double)qf.QuadPart / frames);
            g_fence_wait_ticks = g_acquire_ticks = g_present_ticks = 0;
#if defined(__ANDROID__)
            fprintf(stderr, "[VKSCHED] submit %.2f ms, limiter %.2f ms/frame; pacing after submit\n",
                    (double)g_submit_ticks * 1000.0 / (double)qf.QuadPart / frames,
                    (double)g_pace_ticks * 1000.0 / (double)qf.QuadPart / frames);
            g_submit_ticks = g_pace_ticks = 0;
            if(split_count9 || fallback_count9){
                fprintf(stderr,"[POSE12] async_pairs=%u fenced_pairs=%u\n",split_count9,fallback_count9);
                split_count9=fallback_count9=0;
            }
#endif
            LOG("[VKQUEUE] %u contexts: %llu async, %llu sync submits; %llu busy fences; completed %llu/%llu",
                s_vk_frame_count, (unsigned long long)g_async_submits, (unsigned long long)g_sync_submits,
                (unsigned long long)g_busy_fences, (unsigned long long)g_submits_done,
                (unsigned long long)g_submits_queued);
            g_async_submits = g_sync_submits = g_busy_fences = 0;
            cache_perf_line();
#if defined(__ANDROID__)
            fprintf(stderr,"[VKSTATE] %llu draws, %llu/%llu redundant bind/blend/stencil commands skipped\n",
                (unsigned long long)s_draw_checks,(unsigned long long)s_state_skipped,(unsigned long long)s_state_commands);
            fprintf(stderr,"[VKBIND138] index_binds_skipped=%llu/%llu; identical ring addresses, draws not merged\n",
                (unsigned long long)s_index_skips138,(unsigned long long)s_index_checks138);
            s_index_checks138=s_index_skips138=0;
            s_draw_checks=s_state_commands=s_state_skipped=0;
            fprintf(stderr,"[VKFAST] enabled=%d uniforms: %llu uploaded, %llu reused (%llu bytes); combiner: %llu recent, %llu lookup, %llu generated\n",
                render_fast_enabled(), (unsigned long long)s_uniform_copies,
                (unsigned long long)s_uniform_reuses, (unsigned long long)s_uniform_bytes_saved,
                (unsigned long long)s_comb_recent_hits, (unsigned long long)s_comb_lookups,
                (unsigned long long)s_comb_builds);
            fprintf(stderr,"[PROG24] enabled=%d programs=%u capacity=%u index_slots=512 indexed_lookups=%llu probes=%llu rebuilds=%llu; counters since previous report\n",program_index_enabled24(),vk.prog_n,PROG_SLOTS,(unsigned long long)s_prog_index_lookups24,(unsigned long long)s_prog_index_probes24,(unsigned long long)s_prog_index_rebuild24);
            s_prog_index_lookups24=s_prog_index_probes24=s_prog_index_rebuild24=0;
            s_uniform_copies=s_uniform_reuses=s_uniform_bytes_saved=0;
            s_comb_recent_hits=s_comb_lookups=s_comb_builds=0;
#endif
            {static ULONGLONG last144;if(now-last144>=10000){
                LOG("[VKBARRIER144-10S] precise=%llu broad=%llu",(unsigned long long)s_barrier_precise144,(unsigned long long)s_barrier_broad144);
#if defined(__ANDROID__)
                LOG("[MWCPU146-10S] ps_key_reuse=%llu/%llu program_recent=%llu/%llu combiner_word_hash=%llu; exact state, no guest changes",
                    (unsigned long long)s_ps_early146,(unsigned long long)s_ps_checks146,
                    (unsigned long long)s_prog_hits146,(unsigned long long)s_prog_checks146,
                    (unsigned long long)s_comb_hash146);
                s_ps_early146=s_ps_checks146=s_prog_hits146=s_prog_checks146=s_comb_hash146=0;
#endif
                s_barrier_precise144=s_barrier_broad144=0;last144=now;
            }}
            cache_tick(now);
            fflush(stderr);
            frames = 0;
            last = now;
        }
    }
    frame_begin();
    pass_end();

    if (s_surface_lost && (s_lost_tick++ % 15u) == 0)
        surface_rebuild();
    if (vk.surface && !vk.swap && !s_surface_lost) {
        swapchain_make();
        if (!vk.swap) s_surface_lost = 1;
    }
    int midpoint=0,overlayActive=0;
#if defined(__ANDROID__)
    int replayed=0;
#ifdef VK_GOOGLE_display_timing
    uint64_t original_due14=0;
#endif
acquire_pose:
#endif
    if (vk.swap) {
        /* A short wait: a covered or minimised window may have no image to
         * give, and the title must keep running at its own pace regardless. */
        LARGE_INTEGER qa, qb;
        QueryPerformanceCounter(&qa);
        r = vkAcquireNextImageKHR(vk.dev, vk.swap, 20 * 1000 * 1000ull, vk.acquired,
                                  VK_NULL_HANDLE, &image);
        QueryPerformanceCounter(&qb);
        g_acquire_ticks += (uint64_t)(qb.QuadPart - qa.QuadPart);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            have = 1;
        } else if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            VkSwapchainKHR before = vk.swap;
            swapchain_make();
            if (!vk.swap || vk.swap == before) s_surface_lost = 1;
        } else if (r == VK_ERROR_SURFACE_LOST_KHR) {
            s_surface_lost = 1;
        }
        /* VK_NOT_READY, VK_TIMEOUT: no image free; this frame is not shown. */
    }
    if (have) {
        VkImageBlit blit;
#if defined(__ANDROID__)
        if(!replayed){
            overlayActive=s_have_overlay && s_overlay.active(s_overlay.user);
            midpoint=pose_prepare(overlayActive);
        }
        if(midpoint){
            /* The first fence must not collect textures referenced again by
             * the second command buffer. Both submissions use the same queue. */
            for(int i=0;i<vk.retired_n;++i)
                if(vk.retired[i].after==g_submits_queued+1)
                    vk.retired[i].after=g_submits_queued+2;
        }
#endif
        if(vk.tw==s_alloc_w25&&vk.th==s_alloc_h25)post_apply145();
        VkImage from = vk.color;
        uint32_t source_w144=vk.tw,source_h144=vk.th;
        int post_done144=post_draw144(&from,&source_w144,&source_h144);
        int ramped=post_done144||((vk.tw==s_alloc_w25&&vk.th==s_alloc_h25)?gamma_draw():0);

        if (ramped && !post_done144)
            from = vk.final;                /* already a transfer source */
        else if(!ramped)
            image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        image_layout(vk.cmd, vk.swap_img[image], VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&blit, 0, sizeof blit);
        blit.srcSubresource.aspectMask = blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = blit.dstSubresource.layerCount = 1;
        blit.srcOffsets[1].x = (int32_t)source_w144;
        blit.srcOffsets[1].y = (int32_t)source_h144;
        blit.srcOffsets[1].z = 1;
        present_rect(vk.swap_ext.width, vk.swap_ext.height, blit.dstOffsets);
        present_clear_and_blit(image, from, &blit);
#if !defined(__ANDROID__)
        overlayActive=s_have_overlay && s_overlay.active(s_overlay.user);
#endif
        if (overlay_draw(image,overlayActive))
            shot = shot_record(image);
        else
            image_layout(vk.cmd, vk.swap_img[image], VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        if (!ramped)
            image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    int async = !midpoint && s_vk_frame_count > 1 && !s_vk_wide_rings && !shot
             && (!have || s_vk_present_ready);
#if defined(__ANDROID__)
    if(midpoint && !movie_ready7() && !sprites13.moving){
        VkFrameSlot *slot=&s_vk_frames[s_vk_frame_slot];
        poses.split9=s_vk_frame_count==2 && s_vk_present_ready && !shot &&
            !s_vk_wide_rings && split_ready12(slot) && pose_split9();
        if(poses.split9){async=1;++split_count9;}else ++fallback_count9;
    }
#endif
    VkSemaphore done = async && have ? vk.present_done[image] : VK_NULL_HANDLE;
    if (frame_submit_present(have ? vk.acquired : VK_NULL_HANDLE, done, !async, !midpoint && vk.swap != VK_NULL_HANDLE) != VK_SUCCESS)
        return D3DERR_INVALIDCALL;
    if (shot && s_shot_pending)
        shot_write();
    if (have) {
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        if (done) { pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &done; }
        pi.swapchainCount = 1;
        pi.pSwapchains = &vk.swap;
        pi.pImageIndices = &image;
        LARGE_INTEGER qa, qb;
#if defined(__ANDROID__)
        if(midpoint){
            extern void dj_wait_midpoint7(void);
            dj_wait_midpoint7();
        }
#endif
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
        /* MAILBOX may replace the midpoint if the original follows immediately.
         * Schedule the second image without sleeping the render thread. */
        VkPresentTimeGOOGLE target14={0};
        VkPresentTimesInfoGOOGLE times14={VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE};
        if(timing14){
            uint64_t now14=dj_clock14();
            if(midpoint && !replayed && poses.split9 && defjam_android_combat_active() && now14){
                original_due14=now14+pair_delay14(&pair14,now14);
            }else if(!replayed)pair14=(PairClock14){0};
            if(replayed && !midpoint && now14 && now14<original_due14 && dj_pose_allowed()){
                target14.presentID=++present_id14;
                target14.desiredPresentTime=original_due14;
                times14.swapchainCount=1;
                times14.pTimes=&target14;
                pi.pNext=&times14;
                if(!(target14.presentID%120))
                    LOG("[PACE14] scheduled_pairs=%u lead_us=%u",target14.presentID,
                        (unsigned)((original_due14-now14)/1000));
            }
        }
#endif
        QueryPerformanceCounter(&qa);
        r = vkQueuePresentKHR(vk.queue, &pi);
        QueryPerformanceCounter(&qb);
        g_present_ticks += (uint64_t)(qb.QuadPart - qa.QuadPart);
#if defined(__ANDROID__)
        { /* Reuse existing present ticks even when exact kernel profiling is off. */
            LARGE_INTEGER frequency;QueryPerformanceFrequency(&frequency);
            if(frequency.QuadPart>0)measured_present_ns=(uint64_t)(qb.QuadPart-qa.QuadPart)*1000000000ull/(uint64_t)frequency.QuadPart;
        }
#endif
        /* With an identity preTransform on a rotated Android surface the WSI
         * may legitimately return SUBOPTIMAL forever. Rebuilding in response
         * destroyed and recreated the five-image swap chain every frame,
         * turning a 2-3 ms GPU workload into 40-120 ms frames. OUT_OF_DATE is
         * the state that actually requires recreation; acquisition and the
         * drawable-size check handle a real resize. */
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            VkSwapchainKHR before = vk.swap;
            swapchain_make();
            if (!vk.swap || vk.swap == before) s_surface_lost = 1;
        } else if (r == VK_ERROR_SURFACE_LOST_KHR)
            s_surface_lost = 1;
        else if (r == VK_SUBOPTIMAL_KHR) {
            static int suboptimal_reported;
            if (!suboptimal_reported++)
                LOG("presentation is suboptimal because Android rotates the identity swap chain; continuing without rebuilding");
        }
        trace_pacing();
    } else if (vk.swap && s_have_host && s_host.drawable_size) {
        /* A window that changed size without the swap chain saying so. */
        int w = 0, h = 0;
        s_host.drawable_size(&w, &h, s_host.user);
        if (w > 0 && h > 0 && ((uint32_t)w != vk.swap_ext.width || (uint32_t)h != vk.swap_ext.height))
            swapchain_make();
    }
    if (!have)
        trace_pacing();
#if defined(__ANDROID__)
    int accepted=have&&(r==VK_SUCCESS||r==VK_SUBOPTIMAL_KHR);
    if(accepted)dj_pose_present(midpoint);
    if(midpoint && accepted && poses.enabled) {
        if(!pose_replay())return D3DERR_INVALIDCALL;
        midpoint=movie_ready7() && movie7.phase<movie7.steps;
        replayed=1;have=0;shot=0;measured_present_ns=0;
        goto acquire_pose;
    }
    fg_history_finish(&poses.history,accepted && poses.enabled && !poses.interrupted);
    poses.interrupted=0;
    extern void defjam_android_present_observed(uint64_t present_ns,int accepted);
    defjam_android_present_observed(measured_present_ns,have&&(r==VK_SUCCESS||r==VK_SUBOPTIMAL_KHR));
    if(defjam_kernel_profile_mode)defjam_perf_frame(measured_present_ns,have);
#endif
    frame_advance();
    return D3D_OK;
}

static HRESULT __stdcall dev_GetBackBuffer(IDirect3DDevice8 *s, INT i, DWORD t, IDirect3DSurface8 **pp)
{
    VkBackSurface *b;
    (void)s; (void)i; (void)t;
    if (!pp || !vk.ready)
        return D3DERR_INVALIDCALL;
    b = calloc(1, sizeof *b);
    if (!b)
        return D3DERR_INVALIDCALL;
    b->iface.lpVtbl = &g_sf_vtbl;
    b->ref = 1;
    *pp = &b->iface;
    return D3D_OK;
}

static HRESULT __stdcall dev_BeginScene(IDirect3DDevice8 *s) { (void)s; return D3D_OK; }
static HRESULT __stdcall dev_EndScene(IDirect3DDevice8 *s) { (void)s; return D3D_OK; }

/* The whole target, whatever the scissor and the colour mask say, as the
 * Direct3D 11 backend clears it. */
static HRESULT __stdcall dev_Clear(IDirect3DDevice8 *s, DWORD count, const D3DRECT *rects,
                                   DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    VkClearAttachment att[2];
    VkClearRect rect;
    uint32_t n = 0;

    (void)s; (void)count; (void)rects;
    if (!vk.ready)
        return D3DERR_INVALIDCALL;
    memset(att, 0, sizeof att);
    if (flags & D3DCLEAR_TARGET) {
        att[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        color_to_float(color, att[n].clearValue.color.float32);
        n++;
    }
    if (flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) {
        if (flags & D3DCLEAR_ZBUFFER) att[n].aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (flags & D3DCLEAR_STENCIL) att[n].aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        att[n].clearValue.depthStencil.depth = z;
        att[n].clearValue.depthStencil.stencil = stencil & 0xFF;
        n++;
    }
    if (!n)
        return D3D_OK;
    pass_begin();
    memset(&rect, 0, sizeof rect);
    rect.rect.extent.width = vk.tw;
    rect.rect.extent.height = vk.th;
    rect.layerCount = 1;
#if defined(__ANDROID__)
    if(poses.enabled)pose_clear(att,n,&rect);
#endif
    vkCmdClearAttachments(vk.cmd, n, att, 1, &rect);
    return D3D_OK;
}

static HRESULT __stdcall dev_SetTransform(IDirect3DDevice8 *s, D3DTRANSFORMSTATETYPE st, const D3DMATRIX *m)
{ (void)s; (void)st; (void)m; return D3D_OK; }
static HRESULT __stdcall dev_GetTransform(IDirect3DDevice8 *s, D3DTRANSFORMSTATETYPE st, D3DMATRIX *m)
{ (void)s; (void)st; if (m) memset(m, 0, sizeof *m); return D3D_OK; }

static HRESULT __stdcall dev_SetRenderState(IDirect3DDevice8 *s, D3DRENDERSTATETYPE st, DWORD v)
{
    (void)s;
    if ((DWORD)st < MAX_RS)
        vk.rs[(DWORD)st] = v;
    return D3D_OK;
}
static HRESULT __stdcall dev_GetRenderState(IDirect3DDevice8 *s, D3DRENDERSTATETYPE st, DWORD *pv)
{
    (void)s;
    if (!pv || (DWORD)st >= MAX_RS) return D3DERR_INVALIDCALL;
    *pv = vk.rs[(DWORD)st];
    return D3D_OK;
}
static HRESULT __stdcall dev_SetTextureStageState(IDirect3DDevice8 *s, DWORD stage,
                                                  D3DTEXTURESTAGESTATETYPE type, DWORD v)
{
    (void)s;
    if (stage < STAGES && (DWORD)type < 32 && vk.tss[stage][(DWORD)type]!=v) {
        vk.tss[stage][(DWORD)type] = v;
        if(type==13 || type==14 || (type>=16 && type<=18))
            vk.stage_sampler[stage]=VK_NULL_HANDLE;
    }
    return D3D_OK;
}
static HRESULT __stdcall dev_GetTextureStageState(IDirect3DDevice8 *s, DWORD stage,
                                                  D3DTEXTURESTAGESTATETYPE type, DWORD *pv)
{
    (void)s;
    if (!pv || stage >= STAGES || (DWORD)type >= 32) return D3DERR_INVALIDCALL;
    *pv = vk.tss[stage][(DWORD)type];
    return D3D_OK;
}
static HRESULT __stdcall dev_SetTexture(IDirect3DDevice8 *s, DWORD stage, IDirect3DBaseTexture8 *t)
{
    (void)s;
    if (stage < STAGES)
        vk.tex[stage] = (VkTex *)t;
    return D3D_OK;
}
static HRESULT __stdcall dev_GetTexture(IDirect3DDevice8 *s, DWORD stage, IDirect3DBaseTexture8 **pp)
{
    (void)s;
    if (!pp || stage >= STAGES) return D3DERR_INVALIDCALL;
    *pp = (IDirect3DBaseTexture8 *)vk.tex[stage];
    if (vk.tex[stage])
        vk.tex[stage]->ref++;
    return D3D_OK;
}
static HRESULT __stdcall dev_SetStreamSource(IDirect3DDevice8 *s, UINT n, IDirect3DVertexBuffer8 *vb, UINT stride)
{ (void)s; (void)n; (void)vb; (void)stride; return D3D_OK; }
static HRESULT __stdcall dev_GetStreamSource(IDirect3DDevice8 *s, UINT n, IDirect3DVertexBuffer8 **pp, UINT *stride)
{ (void)s; (void)n; if (pp) *pp = NULL; if (stride) *stride = 0; return D3D_OK; }
static HRESULT __stdcall dev_SetIndices(IDirect3DDevice8 *s, IDirect3DIndexBuffer8 *ib, UINT base)
{ (void)s; (void)ib; (void)base; return D3D_OK; }
static HRESULT __stdcall dev_GetIndices(IDirect3DDevice8 *s, IDirect3DIndexBuffer8 **pp, UINT *base)
{ (void)s; if (pp) *pp = NULL; if (base) *base = 0; return D3D_OK; }

static HRESULT __stdcall dev_DrawPrimitive(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt, UINT start, UINT count)
{ (void)s; (void)pt; (void)start; (void)count; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_DrawIndexedPrimitive(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt,
                                                  UINT minv, UINT nv, UINT start, UINT count)
{ (void)s; (void)pt; (void)minv; (void)nv; (void)start; (void)count; return D3DERR_INVALIDCALL; }

/* Pre-transformed vertices, 28 bytes each: x, y, z, rhw, colour, u, v. */
static HRESULT __stdcall dev_DrawPrimitiveUP(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt,
                                             UINT prims, const void *data, UINT stride)
{
    VkPrimitiveTopology topo;
    uint32_t count, i;
    VkDeviceSize vat;
    const uint8_t *src = data;

    (void)s;
    if (!vk.ready || !data || stride != 28 || !prims)
        return D3DERR_INVALIDCALL;
    switch (pt) {
    case D3DPT_POINTLIST:     topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;     count = prims; break;
    case D3DPT_LINELIST:      topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;      count = prims * 2; break;
    case D3DPT_LINESTRIP:     topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;     count = prims + 1; break;
    case D3DPT_TRIANGLELIST:  topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;  count = prims * 3; break;
    case D3DPT_TRIANGLESTRIP: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; count = prims + 2; break;
    case D3DPT_TRIANGLEFAN:   topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;  count = prims * 3; break;
    default: return D3DERR_INVALIDCALL;
    }

    draw_reserve((VkDeviceSize)count * 28, 0, sizeof(NV2APSConstants) + 32 + 2 * vk.ubo_align);
    vat = ring_take(&vk.vtx, (VkDeviceSize)count * 28, 4);
    if (pt == D3DPT_TRIANGLEFAN) {
        /* Metal has no fans: (0, i+1, i+2) for each triangle. */
        uint8_t *dst = vk.vtx.map + vat;
        for (i = 0; i < prims; i++) {
            memcpy(dst + (size_t)i * 84,      src, 28);
            memcpy(dst + (size_t)i * 84 + 28, src + (size_t)(i + 1) * 28, 28);
            memcpy(dst + (size_t)i * 84 + 56, src + (size_t)(i + 2) * 28, 28);
        }
    } else {
        do { unsigned upload22=dj_fine22(DJ_UPLOAD22); memcpy(vk.vtx.map + vat, src, (size_t)count * 28); dj_trace_end(upload22); } while(0);
    }
    vk.dyn_off[0] = ps_constants();
    vk.dyn_off[2] = frame_constants(1.0f, NULL);
    vk.dyn_off[1] = 0;                      /* unread by this vertex shader */

    pass_begin();
    if (!bind_draw(vk.vs_fixed, 0, 0, topo))
        return D3DERR_INVALIDCALL;
    vkCmdBindVertexBuffers(vk.cmd, 0, 1, &vk.vtx.buf, &vat);
#if defined(__ANDROID__)
    if(poses.enabled){
        pose_capture(3,vat,0,count,0,0,NULL);
        if(sprites13.menu && count<=6 && (pt!=D3DPT_TRIANGLEFAN || prims<=2)){
            uint64_t key=vk.tex[0]?(uint64_t)(uintptr_t)vk.tex[0]->img:0;
            if(pt==D3DPT_TRIANGLEFAN){
                uint8_t expanded[168];
                for(unsigned j=0;j<prims;j++){
                    memcpy(expanded+j*84,src,28);
                    memcpy(expanded+j*84+28,src+(j+1)*28,56);
                }
                sprite_capture13(expanded,count,key,vat);
            }else sprite_capture13(src,count,key,vat);
        }
    }
#endif
    vkCmdDraw(vk.cmd, count, 1, 0, 0);
    return D3D_OK;
}

static HRESULT __stdcall dev_DrawIndexedPrimitiveUP(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt,
        UINT minv, UINT nv, UINT prims, const void *idx, D3DFORMAT ifmt, const void *data, UINT stride)
{ (void)s; (void)pt; (void)minv; (void)nv; (void)prims; (void)idx; (void)ifmt; (void)data; (void)stride;
  return D3DERR_INVALIDCALL; }

static HRESULT __stdcall dev_CreateTexture(IDirect3DDevice8 *s, UINT w, UINT h, UINT levels,
        DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture8 **pp)
{
    VkTex *t;
    uint32_t cb = compressed_bytes(fmt, w, h), longest, most = 1, l;

    (void)s; (void)usage; (void)pool;
    if (!pp || !w || !h || w > 4096 || h > 4096)
        return D3DERR_INVALIDCALL;
    /* One level unless a full chain is asked for (the title makes none; texture packs do). */
    for (longest = w > h ? w : h; longest > 1; longest >>= 1)
        most++;
    if (levels == 0 || levels > MAX_TEX_LEVELS)
        levels = levels ? MAX_TEX_LEVELS : 1;
    if (levels > most)
        levels = most;
    t = calloc(1, sizeof *t);
    if (!t)
        return D3DERR_INVALIDCALL;
    t->iface.lpVtbl = &g_tex_vtbl;
    t->ref = 1;
    t->width = w; t->height = h; t->format = fmt; t->levels = levels;
    if (cb) {
        t->pitch = cb / ((h + 3) / 4);
        t->sys_bytes = cb;
    } else {
        UINT bpp = d3d8_format_bpp(fmt) / 8;
        t->pitch = w * (bpp ? bpp : 4);
        t->sys_bytes = t->pitch * h;
    }
    t->sys = calloc(1, t->sys_bytes);
    if (!t->sys) {
        free(t);
        return D3DERR_INVALIDCALL;
    }
    t->lvl[0] = t->sys;
    t->lvl_pitch[0] = t->pitch;
    for (l = 1; l < levels; l++) {
        uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, lcb = compressed_bytes(fmt, lw, lh), bytes;
        UINT bpp = d3d8_format_bpp(fmt) / 8;
        t->lvl_pitch[l] = lcb ? lcb / ((lh + 3) / 4) : lw * (bpp ? bpp : 4);
        bytes = lcb ? lcb : t->lvl_pitch[l] * lh;
        t->lvl[l] = calloc(1, bytes);
        if (!t->lvl[l]) {
            while (l-- > 1)
                free(t->lvl[l]);
            free(t->sys);
            free(t);
            return D3DERR_INVALIDCALL;
        }
    }
    *pp = &t->iface;
    return D3D_OK;
}

static HRESULT __stdcall dev_CreateVertexBuffer(IDirect3DDevice8 *s, UINT len, DWORD usage,
        DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer8 **pp)
{ (void)s; (void)len; (void)usage; (void)fvf; (void)pool; if (pp) *pp = NULL; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_CreateIndexBuffer(IDirect3DDevice8 *s, UINT len, DWORD usage,
        D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer8 **pp)
{ (void)s; (void)len; (void)usage; (void)fmt; (void)pool; if (pp) *pp = NULL; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_CreateRenderTarget(IDirect3DDevice8 *s, UINT w, UINT h,
        D3DFORMAT fmt, DWORD ms, BOOL lockable, IDirect3DSurface8 **pp)
{ (void)s; (void)w; (void)h; (void)fmt; (void)ms; (void)lockable; if (pp) *pp = NULL; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_CreateDepthStencilSurface(IDirect3DDevice8 *s, UINT w, UINT h,
        D3DFORMAT fmt, DWORD ms, IDirect3DSurface8 **pp)
{ (void)s; (void)w; (void)h; (void)fmt; (void)ms; if (pp) *pp = NULL; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_SetRenderTarget(IDirect3DDevice8 *s, IDirect3DSurface8 *rt, IDirect3DSurface8 *ds)
{ (void)s; (void)rt; (void)ds; return D3D_OK; }
static HRESULT __stdcall dev_GetRenderTarget(IDirect3DDevice8 *s, IDirect3DSurface8 **pp)
{ (void)s; if (pp) *pp = NULL; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_GetDepthStencilSurface(IDirect3DDevice8 *s, IDirect3DSurface8 **pp)
{ (void)s; if (pp) *pp = NULL; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_SetViewport(IDirect3DDevice8 *s, const D3DVIEWPORT8 *vp)
{ (void)s; (void)vp; return D3D_OK; }
static HRESULT __stdcall dev_GetViewport(IDirect3DDevice8 *s, D3DVIEWPORT8 *vp)
{
    (void)s;
    if (!vp) return D3DERR_INVALIDCALL;
    memset(vp, 0, sizeof *vp);
    vp->Width = vk.lw; vp->Height = vk.lh; vp->MaxZ = 1.0f;
    return D3D_OK;
}
static HRESULT __stdcall dev_SetMaterial(IDirect3DDevice8 *s, const D3DMATERIAL8 *m) { (void)s; (void)m; return D3D_OK; }
static HRESULT __stdcall dev_GetMaterial(IDirect3DDevice8 *s, D3DMATERIAL8 *m) { (void)s; (void)m; return D3D_OK; }
static HRESULT __stdcall dev_SetLight(IDirect3DDevice8 *s, DWORD i, const D3DLIGHT8 *l) { (void)s; (void)i; (void)l; return D3D_OK; }
static HRESULT __stdcall dev_GetLight(IDirect3DDevice8 *s, DWORD i, D3DLIGHT8 *l) { (void)s; (void)i; (void)l; return D3D_OK; }
static HRESULT __stdcall dev_LightEnable(IDirect3DDevice8 *s, DWORD i, BOOL en) { (void)s; (void)i; (void)en; return D3D_OK; }
static HRESULT __stdcall dev_SetVertexShader(IDirect3DDevice8 *s, DWORD h) { (void)s; (void)h; return D3D_OK; }
static HRESULT __stdcall dev_GetVertexShader(IDirect3DDevice8 *s, DWORD *p) { (void)s; if (p) *p = 0; return D3D_OK; }
static HRESULT __stdcall dev_SetVertexShaderConstant(IDirect3DDevice8 *s, INT reg, const void *d, DWORD n)
{ (void)s; (void)reg; (void)d; (void)n; return D3D_OK; }
static HRESULT __stdcall dev_SetPixelShader(IDirect3DDevice8 *s, DWORD h) { (void)s; (void)h; return D3D_OK; }
static HRESULT __stdcall dev_GetPixelShader(IDirect3DDevice8 *s, DWORD *p) { (void)s; if (p) *p = 0; return D3D_OK; }
static HRESULT __stdcall dev_SetPixelShaderConstant(IDirect3DDevice8 *s, INT reg, const void *d, DWORD n)
{ (void)s; (void)reg; (void)d; (void)n; return D3D_OK; }
static void __stdcall dev_SetGammaRamp(IDirect3DDevice8 *s, DWORD f, const D3DGAMMARAMP *r) { (void)s; (void)f; (void)r; }
static void __stdcall dev_GetGammaRamp(IDirect3DDevice8 *s, D3DGAMMARAMP *r) { (void)s; (void)r; }
static HRESULT __stdcall dev_SetPalette(IDirect3DDevice8 *s, DWORD n, const void *e) { (void)s; (void)n; (void)e; return D3D_OK; }
static HRESULT __stdcall dev_BeginPush(IDirect3DDevice8 *s, DWORD c, DWORD **pp) { (void)s; (void)c; (void)pp; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_EndPush(IDirect3DDevice8 *s, DWORD *p) { (void)s; (void)p; return D3DERR_INVALIDCALL; }
static HRESULT __stdcall dev_Swap(IDirect3DDevice8 *s, DWORD flags)
{ (void)flags; return dev_Present(s, NULL, NULL, NULL, NULL); }

static const IDirect3DDevice8Vtbl g_device_vtbl = {
    dev_QueryInterface, dev_AddRef, dev_Release,
    dev_GetDirect3D, dev_GetDeviceCaps, dev_GetDisplayMode, dev_GetCreationParameters,
    dev_Reset, dev_Present, dev_GetBackBuffer,
    dev_BeginScene, dev_EndScene, dev_Clear,
    dev_SetTransform, dev_GetTransform,
    dev_SetRenderState, dev_GetRenderState,
    dev_SetTextureStageState, dev_GetTextureStageState,
    dev_SetTexture, dev_GetTexture,
    dev_SetStreamSource, dev_GetStreamSource,
    dev_SetIndices, dev_GetIndices,
    dev_DrawPrimitive, dev_DrawIndexedPrimitive,
    dev_DrawPrimitiveUP, dev_DrawIndexedPrimitiveUP,
    dev_CreateTexture, dev_CreateVertexBuffer, dev_CreateIndexBuffer,
    dev_CreateRenderTarget, dev_CreateDepthStencilSurface,
    dev_SetRenderTarget, dev_GetRenderTarget, dev_GetDepthStencilSurface,
    dev_SetViewport, dev_GetViewport,
    dev_SetMaterial, dev_GetMaterial,
    dev_SetLight, dev_GetLight, dev_LightEnable,
    dev_SetVertexShader, dev_GetVertexShader, dev_SetVertexShaderConstant,
    dev_SetPixelShader, dev_GetPixelShader, dev_SetPixelShaderConstant,
    dev_SetGammaRamp, dev_GetGammaRamp,
    dev_SetPalette,
    dev_BeginPush, dev_EndPush,
    dev_Swap,
};

/* ── Bring-up ──────────────────────────────────────────────────────────── */

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name))
            return 1;
    return 0;
}


/* Each swap image owns its render-finished semaphore. Reacquiring that image
 * proves the previous present consumed the semaphore (CPU frame fences do not). */
static void present_sync_reset(void)
{
    VkSemaphoreCreateInfo ci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    s_vk_present_ready = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (vk.present_done[i]) vkDestroySemaphore(vk.dev, vk.present_done[i], NULL);
        vk.present_done[i] = VK_NULL_HANDLE;
    }
    if (!vk.swap || s_vk_frame_count < 2) return;
    for (unsigned i = 0; i < vk.swap_n; ++i)
        if (vkCreateSemaphore(vk.dev, &ci, NULL, &vk.present_done[i]) != VK_SUCCESS) {
            LOG("render-finished semaphore unavailable; presenting synchronously");
            return;
        }
    s_vk_present_ready = 1;
}

static void swapchain_make(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkSurfaceFormatKHR fmts[64];
    VkPresentModeKHR modes[16];
    uint32_t nf = 64, nm = 16, i;
    VkSwapchainKHR old = vk.swap;
    int w = 0, h = 0;
#if defined(__ANDROID__)
    pose_reset();
#endif

    if (!vk.surface)
        return;
    VKC(vkDeviceWaitIdle(vk.dev));
    if (!frame_drain_pending()) return;
    overlay_release();
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.phys, vk.surface, &caps) != VK_SUCCESS)
        return;
    VkResult formats133=vkGetPhysicalDeviceSurfaceFormatsKHR(vk.phys, vk.surface, &nf, fmts);
    VkResult modes133=vkGetPhysicalDeviceSurfacePresentModesKHR(vk.phys, vk.surface, &nm, modes);
    if ((formats133!=VK_SUCCESS && formats133!=VK_INCOMPLETE) || !nf ||
        (modes133!=VK_SUCCESS && modes133!=VK_INCOMPLETE) || !nm) {
        LOG("[VKCOMPAT133] WSI enumeration failed: formats=%d count=%u modes=%d count=%u",
            (int)formats133,nf,(int)modes133,nm);return;
    }

    ci.surface = vk.surface;
    /* A single UNDEFINED means that the application chooses its colour format. */
    ci.imageFormat = nf==1 && fmts[0].format==VK_FORMAT_UNDEFINED ? VK_FORMAT_R8G8B8A8_UNORM : fmts[0].format;
    ci.imageColorSpace = fmts[0].colorSpace;
    for (i = 0; i < nf; i++) {
        /* A UNORM format: the picture is already display-referred. */
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            ci.imageFormat = fmts[i].format;
            ci.imageColorSpace = fmts[i].colorSpace;
            break;
        }
    }
    overlay_format(ci.imageFormat);
    ci.imageExtent = caps.currentExtent;
    if (caps.currentExtent.width == 0xFFFFFFFFu) {
        if (s_have_host && s_host.drawable_size)
            s_host.drawable_size(&w, &h, s_host.user);
        ci.imageExtent.width = (uint32_t)(w > 0 ? w : 1280);
        ci.imageExtent.height = (uint32_t)(h > 0 ? h : 960);
        if(ci.imageExtent.width<caps.minImageExtent.width)ci.imageExtent.width=caps.minImageExtent.width;
        if(ci.imageExtent.height<caps.minImageExtent.height)ci.imageExtent.height=caps.minImageExtent.height;
        if(ci.imageExtent.width>caps.maxImageExtent.width)ci.imageExtent.width=caps.maxImageExtent.width;
        if(ci.imageExtent.height>caps.maxImageExtent.height)ci.imageExtent.height=caps.maxImageExtent.height;
    }
    if (!ci.imageExtent.width || !ci.imageExtent.height)
        return;                             /* minimised: nothing to show */
#if defined(__ANDROID__)
    ci.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
#else
    ci.minImageCount = caps.minImageCount < 2 ? 2 : caps.minImageCount;
#endif
#if defined(__ANDROID__)
    {const char *v=getenv("DEFJAM_SWAP_IMAGES25");int images=v?atoi(v):0;
     if(images==3||images==5)ci.minImageCount=(uint32_t)images<caps.minImageCount?caps.minImageCount:(uint32_t)images;}
#endif
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount)
        ci.minImageCount = caps.maxImageCount;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (getenv("RECOMP_WINDOW_SHOT") && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    /* This renderer blits an ordinary, landscape-oriented image and does not
     * pre-rotate its geometry.  Advertising currentTransform here told the
     * Android compositor that rotation was already baked into our pixels,
     * which left the whole game 90 degrees sideways.  Identity asks Android
     * to apply the required display transform.  Android exposes identity for
     * this path; retain a defensive fallback for other WSI implementations. */
    ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & ci.compositeAlpha)) {
        uint32_t supported133=(uint32_t)caps.supportedCompositeAlpha;
        if(!supported133){LOG("[VKCOMPAT133] no supported WSI alpha mode");return;}
        ci.compositeAlpha=(VkCompositeAlphaFlagBitsKHR)(supported133 & (~supported133+1u));
    }
    /* The title's own timer paces frames, so the display should not as well
     * unless asked: waiting on both halves the frame rate when they beat.
     * Asked, it still only does on a display refreshing at a multiple of 60
     * -- the Direct3D 11 backend's rule (d3d8_present_interval_for). The
     * Steam Deck OLED's panel runs at 90 Hz and FIFO there held the title to
     * about 40 frames a second. An unknown rate (0) does not sync either, as
     * on Windows: SDL's X11 driver under Xwayland reports none. */
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    {
        unsigned hz = (s_have_host && s_host.refresh_hz) ? s_host.refresh_hz(s_host.user) : 0;
        unsigned k = (hz + 30) / 60, nearest = k * 60;
        unsigned off = hz > nearest ? hz - nearest : nearest - hz;
        int sync = s_vsync && k >= 1 && k <= 4 && off <= 1;
        static unsigned told;
        if (s_vsync && !sync && told++ < 4)
            LOG("display refreshes at %u Hz, not a multiple of 60: vsync not used", hz);
        if (!sync)
            for (i = 0; i < nm; i++)
                if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR || modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
                    ci.presentMode = modes[i];
                    break;
                }
    }
#if defined(__ANDROID__)
    /* Android's compositor still synchronizes display. Prefer MAILBOX under
     * the existing application cap; FIFO is a supported diagnostic fallback.
     * The surface decides the actual image count (the log already had four). */
    const char *preferred=getenv("RECOMP_VK_PRESENT_MODE");
    if(preferred&&!strcmp(preferred,"fifo"))ci.presentMode=VK_PRESENT_MODE_FIFO_KHR;
    else if(preferred&&!strcmp(preferred,"mailbox")) {
        ci.presentMode=VK_PRESENT_MODE_FIFO_KHR;
        for(i=0;i<nm;i++)if(modes[i]==VK_PRESENT_MODE_MAILBOX_KHR){ci.presentMode=modes[i];break;}
    }
#endif
#if defined(__ANDROID__)
    if(getenv("DEFJAM_FIFO22") && atoi(getenv("DEFJAM_FIFO22")))
        ci.presentMode=VK_PRESENT_MODE_FIFO_KHR;
    {const char *v=getenv("DEFJAM_PRESENT_MODE25");int mode=v?atoi(v):0;
     if(mode==1)ci.presentMode=VK_PRESENT_MODE_FIFO_KHR;
     else if(mode==2){ci.presentMode=VK_PRESENT_MODE_FIFO_KHR;for(i=0;i<nm;i++)if(modes[i]==VK_PRESENT_MODE_MAILBOX_KHR){ci.presentMode=modes[i];break;}}}
    LOG("[WSI22] requested_images=%u present_mode=%u; actual image count is driver selected",ci.minImageCount,(unsigned)ci.presentMode);
#endif
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    if (vkCreateSwapchainKHR(vk.dev, &ci, NULL, &vk.swap) != VK_SUCCESS) {
        vk.swap = VK_NULL_HANDLE;
        LOG("could not create a swap chain; drawing without presenting");
    } else {
        vk.swap_n = 8;
        vkGetSwapchainImagesKHR(vk.dev, vk.swap, &vk.swap_n, vk.swap_img);
        vk.swap_ext = ci.imageExtent;
        vk.swap_fmt = ci.imageFormat;
        LOG("swap chain %ux%u, %u images, present mode %d, surface transform 0x%x -> 0x%x",
            ci.imageExtent.width, ci.imageExtent.height, vk.swap_n, (int)ci.presentMode,
            (unsigned)caps.currentTransform, (unsigned)ci.preTransform);
    }
    if (old)
        vkDestroySwapchainKHR(vk.dev, old, NULL);
    present_sync_reset();
}

/* Android destroys the window's surface while the app is in the background; the swap chain
 * then fails for good (SURFACE_LOST) and the picture stays black after coming back. Ask the
 * host for a fresh surface and build a new swap chain on it. */
static void surface_rebuild(void)
{
    VkSurfaceKHR fresh = VK_NULL_HANDLE;
#if defined(__ANDROID__)
    pose_reset();
#endif

    if (!s_have_host || !s_host.create_surface || !vk.inst || !vk.dev)
        return;
    if (!s_host.create_surface(vk.inst, &fresh, s_host.user) || !fresh)
        return;                         /* no window yet: try again a little later */
    VKC(vkDeviceWaitIdle(vk.dev));
    if (!frame_drain_pending()) return;
    overlay_release();
    if (vk.swap) {
        vkDestroySwapchainKHR(vk.dev, vk.swap, NULL);
        vk.swap = VK_NULL_HANDLE;
    }
    if (vk.surface)
        vkDestroySurfaceKHR(vk.inst, vk.surface, NULL);
    vk.surface = fresh;
    swapchain_make();
    if (vk.swap) {
        s_surface_lost = 0;
        LOG("window surface rebuilt after Android destroyed it; presenting again");
    }
}

static int device_make(void)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkPhysicalDeviceFeatures supported144={0},enabled144={0};
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkExtensionProperties iext[256], dext[512];
    VkPhysicalDevice devs[8];
    VkQueueFamilyProperties qf[16];
    VkPhysicalDeviceProperties props;
    const char *inst_ext[32], *dev_ext[8], *layers[1];
    uint32_t n_iext = 256, n_dext = 512, n_inst = 0, n_dev = 0, n_devs = 8, n_qf = 16, i;
    float prio = 1.0f;
    int want_surface = s_have_host && s_host.create_surface && !getenv("RECOMP_HEADLESS");

#if defined(__ANDROID__)
    if (!android_vulkan_loader())
        return 0;
#endif
    vkEnumerateInstanceExtensionProperties(NULL, &n_iext, iext);
    if (want_surface)
        for (i = 0; i < s_host.instance_extension_count && n_inst < 28; i++)
            inst_ext[n_inst++] = s_host.instance_extensions[i];
    /* MoltenVK is a "portability" driver, which the loader hides unless asked. */
    if (has_ext(iext, n_iext, "VK_KHR_portability_enumeration")) {
        inst_ext[n_inst++] = "VK_KHR_portability_enumeration";
        ici.flags |= 0x00000001;            /* ENUMERATE_PORTABILITY */
    }
    if (has_ext(iext, n_iext, "VK_KHR_get_physical_device_properties2"))
        inst_ext[n_inst++] = "VK_KHR_get_physical_device_properties2";
    app.pApplicationName = g_window_title;
    app.apiVersion = VK_API_VERSION_1_1;
#if defined(__ANDROID__)
    /* A 1.0 loader need not export vkEnumerateInstanceVersion. This renderer
     * uses the original render-pass/synchronization APIs, not dynamic rendering. */
    if (vkEnumerateInstanceVersion) {
        uint32_t loader_version = VK_API_VERSION_1_0;
        if (vkEnumerateInstanceVersion(&loader_version) != VK_SUCCESS || loader_version < app.apiVersion)
            app.apiVersion = VK_API_VERSION_1_0;
    } else app.apiVersion = VK_API_VERSION_1_0;
#endif
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = n_inst;
    ici.ppEnabledExtensionNames = inst_ext;
    if (getenv("RECOMP_VK_VALIDATE")) {
        layers[0] = "VK_LAYER_KHRONOS_validation";
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = layers;
    }
    if (vkCreateInstance(&ici, NULL, &vk.inst) != VK_SUCCESS) {
        ici.enabledLayerCount = 0;
        if (vkCreateInstance(&ici, NULL, &vk.inst) != VK_SUCCESS) {
#if defined(__ANDROID__)
            if (android_fallback_after_probe("instance creation failed"))
                return device_make();
#endif
            LOG("no Vulkan instance (is a Vulkan driver installed?)");
            return 0;
        }
    }
#if defined(__ANDROID__)
    volkLoadInstance(vk.inst);
#endif
    if (vkEnumeratePhysicalDevices(vk.inst, &n_devs, devs) < 0 || !n_devs) {
#if defined(__ANDROID__)
        vkDestroyInstance(vk.inst, NULL);
        vk.inst = VK_NULL_HANDLE;
        if (android_fallback_after_probe("no compatible Vulkan device was exposed"))
            return device_make();
#endif
        LOG("no Vulkan device");
        return 0;
    }
    vk.phys = devs[0];
    for (i = 0; i < n_devs; i++) {
        vkGetPhysicalDeviceProperties(devs[i], &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            vk.phys = devs[i];
            break;
        }
    }
    vkGetPhysicalDeviceProperties(vk.phys, &props);
#if defined(__ANDROID__)
    extern void defjam_sched_gpu(const char *name);
    defjam_sched_gpu(props.deviceName);
#endif
    vkGetPhysicalDeviceMemoryProperties(vk.phys, &vk.memprops);
    vk.ubo_align = props.limits.minUniformBufferOffsetAlignment;
    if (vk.ubo_align < 16)
        vk.ubo_align = 16;

    if (want_surface) {
        if (!s_host.create_surface(vk.inst, &vk.surface, s_host.user)) {
#if defined(__ANDROID__)
            if (s_android_loader == ANDROID_LOADER_CUSTOM) {
                vkDestroyInstance(vk.inst, NULL);
                vk.inst = VK_NULL_HANDLE;
                if (android_fallback_after_probe("window surface creation failed"))
                    return device_make();
            }
#endif
            LOG("the host made no surface; drawing without presenting");
            vk.surface = VK_NULL_HANDLE;
        }
    }

    vkGetPhysicalDeviceQueueFamilyProperties(vk.phys, &n_qf, qf);
    vk.qfam = 0xFFFFFFFFu;
    for (i = 0; i < n_qf; i++) {
        VkBool32 ok = VK_TRUE;
        if (!(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        if (vk.surface)
            vkGetPhysicalDeviceSurfaceSupportKHR(vk.phys, i, vk.surface, &ok);
        if (ok) {
            vk.qfam = i;
            break;
        }
    }
    if (vk.qfam == 0xFFFFFFFFu) {
        LOG("no queue family that draws%s", vk.surface ? " and presents" : "");
        return 0;
    }

    vkEnumerateDeviceExtensionProperties(vk.phys, NULL, &n_dext, dext);
    if (vk.surface)
        dev_ext[n_dev++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (has_ext(dext, n_dext, "VK_KHR_portability_subset"))
        dev_ext[n_dev++] = "VK_KHR_portability_subset";
    /* VkViewport.height is negative in the Xbox clip-space path. On a 1.0
     * physical device this requires maintenance1 to be explicitly enabled. */
    if(props.apiVersion<VK_API_VERSION_1_1){
        if(!has_ext(dext,n_dext,"VK_KHR_maintenance1")){
            LOG("[VKCOMPAT133] Vulkan1.0 device lacks maintenance1 required by Xbox viewport orientation");return 0;
        }
        dev_ext[n_dev++]="VK_KHR_maintenance1";
        LOG("[VKCOMPAT133] maintenance1 enabled for Vulkan1.0 negative viewport");
    }
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    pair14=(PairClock14){0};
    timing14=vk.surface && has_ext(dext,n_dext,VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    if(timing14)dev_ext[n_dev++]=VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
#endif
    qci.queueFamilyIndex = vk.qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = n_dev;
    dci.ppEnabledExtensionNames = dev_ext;
    vkGetPhysicalDeviceFeatures(vk.phys,&supported144);
    enabled144.samplerAnisotropy=supported144.samplerAnisotropy;
    dci.pEnabledFeatures=&enabled144;
    s_anisotropy_max144=supported144.samplerAnisotropy?props.limits.maxSamplerAnisotropy:1.0f;
    VkResult device_result27=vkCreateDevice(vk.phys, &dci, NULL, &vk.dev);
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    if(timing14 && device_result27!=VK_SUCCESS){
        timing14=0;
        dci.enabledExtensionCount=--n_dev;
        device_result27=vkCreateDevice(vk.phys,&dci,NULL,&vk.dev);
    }
    LOG("[PACE14] display_timing=%d",timing14);
#endif
    if (device_result27 != VK_SUCCESS) {
#if defined(__ANDROID__)
        if (s_android_loader == ANDROID_LOADER_CUSTOM) {
            if (vk.surface)
                vkDestroySurfaceKHR(vk.inst, vk.surface, NULL);
            vk.surface = VK_NULL_HANDLE;
            vkDestroyInstance(vk.inst, NULL);
            vk.inst = VK_NULL_HANDLE;
            if (android_fallback_after_probe("logical device creation failed"))
                return device_make();
        }
#endif
        LOG("no Vulkan logical device");
        return 0;
    }
#if defined(__ANDROID__)
    volkLoadDevice(vk.dev);
#endif
    vkGetDeviceQueue(vk.dev, vk.qfam, 0, &vk.queue);
    LOG("%s, Vulkan %u.%u.%u%s%s", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
        VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
        vk.surface ? "" : " (no window: off screen)",
#if defined(__ANDROID__)
        s_android_loader == ANDROID_LOADER_CUSTOM ? " [Turnip/custom]" : " [system]"
#else
        ""
#endif
        );
    return 1;
}


static void frame_slots_make(const VkDescriptorPoolCreateInfo *dpci)
{
    VkFrameSlot *f = &s_vk_frames[0];
    memset(s_vk_frames, 0, sizeof s_vk_frames);
    f->pool = vk.pool; f->cmd = vk.cmd; f->cmd_up = vk.cmd_up;
    f->fence = vk.fence; f->acquired = vk.acquired; f->dpool = vk.dpool;
    s_vk_frame_slot = 0; s_vk_frame_count = 1; s_vk_wide_rings = 0;
#if defined(__ANDROID__)
    const char *enabled = getenv("RECOMP_VK_ASYNC");
    if (!(enabled && *enabled == '0')) {
        VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkCommandBuffer cbs[2];
        f = &s_vk_frames[1];
        pci.queueFamilyIndex = vk.qfam; pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 2;
        if (vkCreateCommandPool(vk.dev, &pci, NULL, &f->pool) == VK_SUCCESS) {
            ai.commandPool = f->pool;
            if (vkAllocateCommandBuffers(vk.dev, &ai, cbs) == VK_SUCCESS
                && vkCreateFence(vk.dev, &fi, NULL, &f->fence) == VK_SUCCESS
                && vkCreateSemaphore(vk.dev, &si, NULL, &f->acquired) == VK_SUCCESS
                && vkCreateDescriptorPool(vk.dev, dpci, NULL, &f->dpool) == VK_SUCCESS) {
                f->cmd = cbs[0]; f->cmd_up = cbs[1]; s_vk_frame_count = 2;
            }
        }
        if (s_vk_frame_count < 2) {
            if (f->dpool) vkDestroyDescriptorPool(vk.dev, f->dpool, NULL);
            if (f->acquired) vkDestroySemaphore(vk.dev, f->acquired, NULL);
            if (f->fence) vkDestroyFence(vk.dev, f->fence, NULL);
            if (f->pool) vkDestroyCommandPool(vk.dev, f->pool, NULL);
            memset(f, 0, sizeof *f);
        }
    }
#else
    (void)dpci;
#endif
    LOG("render queue: %u context(s), disjoint mapped ring ranges; async %s",
        s_vk_frame_count, s_vk_frame_count > 1 ? "enabled" : "disabled");
}

static int resources_make(void)
{
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkAttachmentDescription att[2];
    VkSubpassDependency dep = {0};
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub;
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    VkFramebufferCreateInfo fbci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    VkDescriptorSetLayoutBinding b[3 + 2 * STAGES];
    VkDescriptorSetLayoutCreateInfo dlci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize ps[3];
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkFormatProperties fp;
    VkCommandBuffer cbs[2];
    VkImageView views[2];
    VkImageAspectFlags daspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    int i;

    s_fxaa = 0;
    s_upscale144=option144("RECOMP_VK_FSR144",0,0,1);
    s_filter144=option144("RECOMP_VK_FILTER144",0,0,5);
    s_spatial34=option144("RECOMP_VK_SPATIAL34",0,0,2);
    LOG("[SPATIAL34] scaler=%d (0 original, 1 bicubic, 2 Lanczos-2); FG unavailable while active",s_spatial34);
    s_anisotropy144=(unsigned)option144("RECOMP_VK_ANISO144",1,1,16);
    s_preload144=option144("RECOMP_VK_PRELOAD144",1,0,1);
    s_sharpness144=option144("RECOMP_VK_SHARPNESS144",80,0,200)/100.f;
    LOG("[MW144] FSR1=%d filter=%d anisotropy=%u (device max %.0f) preload=%d; presentation only",s_upscale144,s_filter144,s_anisotropy144,s_anisotropy_max144,s_preload144);
#if defined(__ANDROID__)
    const char *aa = getenv("RECOMP_VK_FXAA");
    if (aa && !strcmp(aa, "1")) {
        vkGetPhysicalDeviceFormatProperties(vk.phys, VK_FORMAT_R8G8B8A8_UNORM, &fp);
        s_fxaa = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        LOG("FXAA %s (optional quality pass; additional GPU cost)", s_fxaa ? "enabled" : "unsupported; disabled");
    }
#endif

    /* 24-bit depth with stencil is what the console has; Apple GPUs offer
     * only the 32-bit float one. */
    {
        const VkFormat depth_candidates133[] = {VK_FORMAT_D24_UNORM_S8_UINT,
            VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT};
        vk.depth_fmt = VK_FORMAT_UNDEFINED;
        for (unsigned k = 0; k < sizeof depth_candidates133 / sizeof depth_candidates133[0]; k++) {
            vkGetPhysicalDeviceFormatProperties(vk.phys, depth_candidates133[k], &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                vk.depth_fmt = depth_candidates133[k]; break;
            }
        }
        if (vk.depth_fmt == VK_FORMAT_UNDEFINED) {
            LOG("[VKCOMPAT133] no supported depth+stencil attachment; game rendering cannot start safely");
            return 0;
        }
        vkGetPhysicalDeviceFormatProperties(vk.phys, VK_FORMAT_B8G8R8A8_UNORM, &fp);
        s_fixed_color_rgba133 = !(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
        if (s_fixed_color_rgba133) {
            vkGetPhysicalDeviceFormatProperties(vk.phys, VK_FORMAT_R8G8B8A8_UNORM, &fp);
            if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
                LOG("[VKCOMPAT133] neither BGRA8 nor RGBA8 vertex colours supported"); return 0;
            }
        }
        LOG("[VKCOMPAT133] fixed vertex colour=%s, depth+stencil format=%u; capability-based path",
            s_fixed_color_rgba133 ? "RGBA8 with shader BGRA swizzle" : "BGRA8", (unsigned)vk.depth_fmt);
    }

    pci.queueFamilyIndex = vk.qfam;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vkCreateCommandPool(vk.dev, &pci, NULL, &vk.pool) != VK_SUCCESS)
        return 0;
    cai.commandPool = vk.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 2;
    if (vkAllocateCommandBuffers(vk.dev, &cai, cbs) != VK_SUCCESS)
        return 0;
    vk.cmd = cbs[0];
    vk.cmd_up = cbs[1];
    if (vkCreateFence(vk.dev, &fci, NULL, &vk.fence) != VK_SUCCESS)
        return 0;
    {
        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (vkCreateSemaphore(vk.dev, &sci, NULL, &vk.acquired) != VK_SUCCESS)
            return 0;
    }

    VkImageUsageFlags depthUsage=VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
#if defined(__ANDROID__)
    VkImageFormatProperties poseFormat;
    poseDepthTransfer=vkGetPhysicalDeviceImageFormatProperties(vk.phys,vk.depth_fmt,
        VK_IMAGE_TYPE_2D,VK_IMAGE_TILING_OPTIMAL,depthUsage|POSE_TRANSFER,0,&poseFormat)==VK_SUCCESS
        && poseFormat.maxExtent.width>=vk.tw && poseFormat.maxExtent.height>=vk.th;
    if(poseDepthTransfer)depthUsage|=POSE_TRANSFER;
#endif
    if (!image_make(vk.tw, vk.th, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                    | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &vk.color, &vk.color_mem, &vk.color_view)
            || !image_make(vk.tw, vk.th, vk.depth_fmt, depthUsage,
                           daspect, &vk.depth, &vk.depth_mem, &vk.depth_view)
            || !image_make(1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, &vk.dummy, &vk.dummy_mem, &vk.dummy_view))
        return 0;

    memset(att, 0, sizeof att);
    att[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    att[1].format = vk.depth_fmt;
    for (i = 0; i < 2; i++) {
        att[i].samples = VK_SAMPLE_COUNT_1_BIT;
        att[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    att[0].initialLayout = att[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att[1].initialLayout = att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    memset(&sub, 0, sizeof sub);
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &cref;
    sub.pDepthStencilAttachment = &dref;
    rpci.attachmentCount = 2;
    rpci.pAttachments = att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                     | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                     | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                      | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    rpci.dependencyCount = 1; rpci.pDependencies = &dep;
    if (vkCreateRenderPass(vk.dev, &rpci, NULL, &vk.pass) != VK_SUCCESS)
        return 0;
    views[0] = vk.color_view;
    views[1] = vk.depth_view;
    fbci.renderPass = vk.pass;
    fbci.attachmentCount = 2;
    fbci.pAttachments = views;
    fbci.width = vk.tw;
    fbci.height = vk.th;
    fbci.layers = 1;
    if (vkCreateFramebuffer(vk.dev, &fbci, NULL, &vk.fb) != VK_SUCCESS)
        return 0;

    /* Bindings as the HLSL registers map: b0-b2 at 0-2, t0-t3 at 8-11,
     * s0-s3 at 16-19 (the bases given to shaderc below). */
    memset(b, 0, sizeof b);
    for (i = 0; i < 3; i++) {
        b[i].binding = (uint32_t)i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        b[i].descriptorCount = 1;
        b[i].stageFlags = i == 0 ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    }
    for (i = 0; i < STAGES; i++) {
        b[3 + i].binding = 8 + (uint32_t)i;
        b[3 + i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        b[3 + i].descriptorCount = 1;
        b[3 + i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        b[3 + STAGES + i].binding = 16 + (uint32_t)i;
        b[3 + STAGES + i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        b[3 + STAGES + i].descriptorCount = 1;
        b[3 + STAGES + i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    dlci.bindingCount = 3 + 2 * STAGES;
    dlci.pBindings = b;
    if (vkCreateDescriptorSetLayout(vk.dev, &dlci, NULL, &vk.dsl) != VK_SUCCESS)
        return 0;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &vk.dsl;
    if (vkCreatePipelineLayout(vk.dev, &plci, NULL, &vk.pl) != VK_SUCCESS)
        return 0;
    ps[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; ps[0].descriptorCount = 3 * 8192;
    ps[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;          ps[1].descriptorCount = STAGES * 8192;
    ps[2].type = VK_DESCRIPTOR_TYPE_SAMPLER;                ps[2].descriptorCount = STAGES * 8192;
    dpci.maxSets = 8192;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = ps;
    if (vkCreateDescriptorPool(vk.dev, &dpci, NULL, &vk.dpool) != VK_SUCCESS)
        return 0;

    if (!ring_make(&vk.vtx, 48u << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
            || !ring_make(&vk.idx, 4u << 20, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
            || !ring_make(&vk.ubo, 16u << 20, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)
            || !ring_make(&vk.stage, 64u << 20, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
            || !ring_make_ex(&vk.readback, (VkDeviceSize)vk.tw * vk.th * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1))
        return 0;

    frame_slots_make(&dpci);

    /* The attachments into the layouts the render pass expects, and the
     * stand-in for an empty stage cleared to nothing, as Direct3D samples it. */
    {
        VkClearColorValue zero;
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        memset(&zero, 0, sizeof zero);
        VKC(vkBeginCommandBuffer(vk.cmd, &bi));
        image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(vk.cmd, vk.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        image_layout(vk.cmd, vk.color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        image_layout(vk.cmd, vk.depth, daspect, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        image_layout(vk.cmd, vk.dummy, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(vk.cmd, vk.dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        image_layout(vk.cmd, vk.dummy, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VKC(vkEndCommandBuffer(vk.cmd));
        si.commandBufferCount = 1;
        si.pCommandBuffers = &vk.cmd;
        VKC(vkQueueSubmit(vk.queue, 1, &si, vk.fence));
        VKC(vkWaitForFences(vk.dev, 1, &vk.fence, VK_TRUE, UINT64_MAX));
    }

    vk.sc = shaderc_compiler_initialize();
    vk.sc_opts = shaderc_compile_options_initialize();
    if (!vk.sc || !vk.sc_opts)
        return 0;
    shaderc_compile_options_set_source_language(vk.sc_opts, shaderc_source_language_hlsl);
    shaderc_compile_options_set_hlsl_io_mapping(vk.sc_opts, true);
    shaderc_compile_options_set_hlsl_offsets(vk.sc_opts, true);
    shaderc_compile_options_set_auto_map_locations(vk.sc_opts, true);
    shaderc_compile_options_set_binding_base(vk.sc_opts, shaderc_uniform_kind_buffer, 0);
    shaderc_compile_options_set_binding_base(vk.sc_opts, shaderc_uniform_kind_texture, 8);
    shaderc_compile_options_set_binding_base(vk.sc_opts, shaderc_uniform_kind_sampler, 16);
    shaderc_compile_options_set_optimization_level(vk.sc_opts, shaderc_optimization_level_performance);
    cache_open();
    warm_load144();
    if (s_fixed_color_rgba133) {
        char rgba_shader133[sizeof(s_vs_fixed) + 16];
        const char *colour133 = strstr(s_vs_fixed, "o.diffuse = i.color;");
        if (!colour133) return 0;
        size_t prefix133 = (size_t)(colour133 - s_vs_fixed);
        memcpy(rgba_shader133, s_vs_fixed, prefix133);
        snprintf(rgba_shader133 + prefix133, sizeof(rgba_shader133) - prefix133,
            "o.diffuse = i.color.bgra;%s", colour133 + strlen("o.diffuse = i.color;"));
        /* SPIR-V cache keys include the HLSL bytes, so the two paths never alias. */
        vk.vs_fixed = shader_make(rgba_shader133, 1, "vs_fixed_rgba133");
    } else vk.vs_fixed = shader_make(s_vs_fixed, 1, "vs_fixed");
    vk.ps_tex = shader_make(s_ps_tex, 0, "ps_tex");
    vk.ps_notex = shader_make(s_ps_notex, 0, "ps_notex");
    /* FXAA now shares the live presentation screen. The original gamma pass
     * remains gamma-only, so its immutable layout/UBO never changes at runtime. */
    s_quality_fxaa145=s_fxaa;s_fxaa=0;
    post_prepare144();
    return vk.vs_fixed && vk.ps_tex && vk.ps_notex;
}

static HRESULT __stdcall d3d_QueryInterface(IDirect3D8 *s, const IID *iid, void **pp)
{ (void)s; (void)iid; (void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall d3d_AddRef(IDirect3D8 *s)  { (void)s; return 1; }
static ULONG __stdcall d3d_Release(IDirect3D8 *s) { (void)s; return 0; }

static HRESULT __stdcall d3d_CreateDevice(IDirect3D8 *s, UINT adapter, DWORD devtype,
        HWND hwnd, DWORD flags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice8 **out)
{
    (void)s; (void)adapter; (void)devtype; (void)hwnd; (void)flags;
    if (!out || !pp)
        return D3DERR_INVALIDCALL;
    if (g_device_made) {
        *out = &g_device;
        return D3D_OK;
    }
    memset(&vk, 0, sizeof vk);
    vk.lw = pp->BackBufferWidth ? pp->BackBufferWidth : 640;
    vk.lh = pp->BackBufferHeight ? pp->BackBufferHeight : 480;
    vk.scale = s_scaling ? s_render_scale : 1;
    vk.tw = s_scaling ? d3d8_canvas_width(vk.lw, vk.lh, vk.scale, s_canvas_num, s_canvas_den)
                      : vk.lw * vk.scale;
    vk.th = vk.lh * vk.scale;
    if(s_scaling && s_render_height151){
        vk.th=s_render_height151;
        uint64_t numerator=(uint64_t)vk.lw*vk.th,denominator=vk.lh;
        if(s_canvas_num&&s_canvas_den&&(uint64_t)s_canvas_num*vk.lh>(uint64_t)s_canvas_den*vk.lw){
            numerator=(uint64_t)vk.th*s_canvas_num;denominator=s_canvas_den;
        }
        vk.tw=(uint32_t)((numerator+denominator/2)/denominator);
        vk.tw=(vk.tw+1u)&~1u;
    }
    if (!device_make()) {
        LOG("the device could not be created");return D3DERR_INVALIDCALL;
    }
#if defined(__ANDROID__)
    if(defjam_power25_eco()&&defjam_sched_low_end()){
        uint32_t before_h=vk.th;
        if(before_h>480){vk.th=480;vk.tw=(uint32_t)(((uint64_t)vk.tw*480+before_h/2)/before_h);vk.tw=(vk.tw+1u)&~1u;}
        setenv("RECOMP_VK_ANISO144","1",1);setenv("RECOMP_VK_FSR144","0",1);
        LOG("[ECO25] startup internal=%ux%u aniso=1 FSR=off; manual higher resolution requires eco_resolution25=0",vk.tw,vk.th);
    }
#endif
    {
        VkPhysicalDeviceProperties limits151;vkGetPhysicalDeviceProperties(vk.phys,&limits151);
        uint32_t maxw=limits151.limits.maxFramebufferWidth,maxh=limits151.limits.maxFramebufferHeight;
        if(maxw>limits151.limits.maxImageDimension2D)maxw=limits151.limits.maxImageDimension2D;
        if(maxh>limits151.limits.maxImageDimension2D)maxh=limits151.limits.maxImageDimension2D;
        if(vk.tw>maxw||vk.th>maxh){
            double ratio=(double)maxw/vk.tw,vertical=(double)maxh/vk.th;if(vertical<ratio)ratio=vertical;
            vk.tw=((uint32_t)(vk.tw*ratio))&~1u;vk.th=((uint32_t)(vk.th*ratio))&~1u;
            LOG("[RES151] device limit: requested %up; actual %ux%u",s_render_height151,vk.tw,vk.th);
        }
        LOG("[RES151] internal %ux%u; height selection=%u (0=legacy scale)",vk.tw,vk.th,s_render_height151);
    }
    s_alloc_w25=vk.tw;s_alloc_h25=vk.th;
    if (!resources_make()) {
        LOG("the device could not be created");
        return D3DERR_INVALIDCALL;
    }
    vk.rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    vk.rs[D3DRS_ZWRITEENABLE] = 1;
    vk.rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    vk.rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    vk.rs[D3DRS_BLENDOP] = 1;
    vk.rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    vk.rs[D3DRS_COLORWRITEENABLE] = 0xF;
    vk.ready = 1;
    {
        static int registered;
        if (!registered++)
            atexit(cache_save_at_exit);
    }
    if (vk.surface)
        swapchain_make();
    LOG("ready: %ux%u target (%ux%u at scale %u), depth format %s", vk.tw, vk.th, vk.lw, vk.lh,
        vk.scale, vk.depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" :
        vk.depth_fmt == VK_FORMAT_D16_UNORM_S8_UINT ? "D16S8" : "D32FS8");
    g_device.lpVtbl = &g_device_vtbl;
    g_device_made = 1;
    *out = &g_device;
    return D3D_OK;
}

static const IDirect3D8Vtbl g_d3d8_vtbl = {
    d3d_QueryInterface, d3d_AddRef, d3d_Release,
    d3d_CreateDevice,
};
static IDirect3D8 g_d3d8 = { &g_d3d8_vtbl };

/* ── Public ────────────────────────────────────────────────────────────── */

IDirect3D8 *xbox_Direct3DCreate8(UINT sdk) { (void)sdk; return &g_d3d8; }
IDirect3DDevice8 *xbox_GetD3DDevice(void) { return g_device_made ? &g_device : NULL; }
IDirect3DDevice8 *d3d8_GetDevice(void) { return xbox_GetD3DDevice(); }
void d3d8_PresentFrame(void) { if (g_device_made) dev_Present(&g_device, NULL, NULL, NULL, NULL); }
unsigned d3d8_GetRenderScale(void) { return vk.scale ? vk.scale : 1; }
/* Host pixels per title pixel, across and down (a widescreen canvas is wider). */
float d3d8_GetCanvasScaleX(void) { return vk.lw ? (float)vk.tw / (float)vk.lw : (float)d3d8_GetRenderScale(); }
float d3d8_GetCanvasScaleY(void) { return vk.lh ? (float)vk.th / (float)vk.lh : (float)d3d8_GetRenderScale(); }
UINT d3d8_GetBackbufferWidth(void) { return vk.lw; }
UINT d3d8_GetBackbufferHeight(void) { return vk.lh; }
