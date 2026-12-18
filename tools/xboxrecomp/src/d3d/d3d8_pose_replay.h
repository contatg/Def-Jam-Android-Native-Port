/* Android render thread only. Capture draw state, never guest RAM or input.
 * Replay is only valid in the same frame slot, before pool/resource recycling. */
#include "d3d8_framegen.h"
/* Track the midpoint-to-midpoint period, not the short gap inside a pair.
 * A skipped pair or pause must not stretch the next frame. */
typedef struct { uint64_t last, period; } PairClock14;
static inline uint64_t pair_delay14(PairClock14 *p,uint64_t now){
    uint64_t dt=now>p->last?now-p->last:0;
    if(!p->last || dt<14000000 || dt>45000000)p->period=0;
    else {
        p->period=p->period?(3*p->period+dt)/4:dt;
        if(dt<p->period)p->period=dt;
    }
    p->last=now;
    uint64_t delay=p->period/2;
    if(delay<8333333)return 8333333;
    return delay>16666666?16666666:delay;
}
extern int dj_pose_allowed(void);
extern int dj_movie_only7(void);
extern int dj_menu13(void);
extern void dj_pose_present(int middle);
typedef struct {
    VkPipeline pipeline;
    VkDescriptorSet descriptors;
    VkDeviceSize vertex, index;
    uint32_t offsets[3], count, kind, stencil[3];
    VkRect2D scissor;
    float blend[4];
    VkClearAttachment clear[2];
    VkClearRect rect;
} PoseDraw;
static struct {
    FgHistory history;
    PoseDraw draws[2048];
    unsigned n, cleared, preserve;
    int reject;
    int enabled, interrupted, split9;
    ULONGLONG previous_ms;
} poses;

/* Transformed menu sprites: match by draw order, texture, geometry, UVs
 * and depth. Only XY and colour change. Never read back a mapped buffer. */
typedef struct {
    uint64_t texture;
    VkPipeline pipeline;
    VkDeviceSize offset;
    unsigned count,changed;
    uint8_t data[6][28];
} Sprite13;
static struct {
    Sprite13 slots[2][256];
    unsigned bank,n,prior,moving;
    int menu;
} sprites13;
static void sprite_capture13(const uint8_t *src,unsigned count,uint64_t texture,VkDeviceSize offset){
    if(!sprites13.menu || !src || !count || count>6 || sprites13.n>=256)return;
    unsigned i=sprites13.n++;
    Sprite13 *cur=&sprites13.slots[sprites13.bank][i],*prev=&sprites13.slots[sprites13.bank^1][i];
    cur->texture=texture;cur->pipeline=vk.bound_pipe;cur->count=count;cur->offset=offset;cur->changed=0;
    memcpy(cur->data,src,count*28);
    if(i>=sprites13.prior || texture!=prev->texture || cur->pipeline!=prev->pipeline || count!=prev->count)return;
    int changed=0;
    float motion14[2]={0};
    for(unsigned k=0;k<count;k++){
        const uint8_t *a=prev->data[k], *b=cur->data[k];
        if(memcmp(a+8,b+8,8) || memcmp(a+20,b+20,8))return;
        float p[2],q[2];memcpy(p,a,8);memcpy(q,b,8);
        for(unsigned j=0;j<2;j++){
            if(!isfinite(p[j]) || !isfinite(q[j]) || fabsf(p[j]-q[j])>48.f)return;
            /* Reject a mismatched glyph or a re-used draw slot that would
             * shear the quad on alternating frames. */
            float delta=q[j]-p[j];
            if(!k)motion14[j]=delta;
            else if(fabsf(delta-motion14[j])>0.5f)return;
            changed|=p[j]!=q[j];
        }
        changed|=memcmp(a+16,b+16,4)!=0;
    }
    if(changed){cur->changed=1;++sprites13.moving;}
}
static void sprite_write13(int restore){
    for(unsigned i=0;i<sprites13.n;i++){
        const Sprite13 *cur=&sprites13.slots[sprites13.bank][i],*prev=&sprites13.slots[sprites13.bank^1][i];
        if(!cur->changed)continue;
        uint8_t *dst=vk.vtx.map+cur->offset;
        if(restore){memcpy(dst,cur->data,cur->count*28);continue;}
        for(unsigned k=0;k<cur->count;k++,dst+=28){
            const uint8_t *a=prev->data[k],*b=cur->data[k];
            float p[2],q[2];memcpy(p,a,8);memcpy(q,b,8);
            for(unsigned j=0;j<2;j++)q[j]=.5f*(p[j]+q[j]);
            memcpy(dst,q,8);
            for(unsigned j=16;j<20;j++)dst[j]=(uint8_t)(((unsigned)a[j]+b[j])/2);
        }
    }
}
static void pose_reset(void) {
    sprites13.n=sprites13.prior=sprites13.moving=0;
    fg_history_free(&poses.history);
    poses.n=poses.enabled=poses.interrupted=poses.cleared=0;
    poses.previous_ms=0;
}
static void pose_begin(void) {
    poses.split9=0;
    poses.n=poses.cleared=poses.preserve=0;poses.reject=0;
    poses.enabled=!poses.interrupted && dj_pose_allowed() && fg_history_alloc(&poses.history);
    sprites13.menu=poses.enabled && dj_menu13();
    sprites13.prior=sprites13.menu?sprites13.n:0;
    sprites13.n=sprites13.moving=0;sprites13.bank^=1;
    fg_history_begin(&poses.history);
    if(!poses.enabled) poses.history.previous_n=0;
}
static PoseDraw *pose_slot(void) {
    if(!poses.enabled)return NULL;
    if(poses.n>=sizeof poses.draws/sizeof *poses.draws) {
        poses.enabled=0;poses.reject=6;
        return NULL;
    }
    return &poses.draws[poses.n++];
}
static void pose_clear(const VkClearAttachment *att,unsigned n,const VkClearRect *rect) {
    PoseDraw *d=pose_slot();
    if(!d)return;
    d->kind=0; d->count=n; d->rect=*rect;
    memcpy(d->clear,att,n*sizeof *att);
    for(unsigned i=0;i<n;i++)poses.cleared|=att[i].aspectMask;
}
static void pose_capture(unsigned kind,VkDeviceSize vertex,VkDeviceSize index,
                         unsigned count,uint32_t shader,unsigned vertices,const float *constants) {
    PoseDraw *d=pose_slot();
    if(!d)return;
    unsigned required=VK_IMAGE_ASPECT_COLOR_BIT;
    if(vk.rs[D3DRS_ZENABLE])required|=VK_IMAGE_ASPECT_DEPTH_BIT;
    if(vk.rs[D3DRS_STENCILENABLE])required|=VK_IMAGE_ASPECT_STENCIL_BIT;
    if(!vk.emitted_scissor_valid){poses.enabled=0;poses.reject=14;return;}
    /* A later clear cannot undo an earlier draw's dependency on the old contents. */
    poses.preserve|=required&~poses.cleared;
    d->kind=kind;d->vertex=vertex;d->index=index;d->count=count;
    d->pipeline=vk.bound_pipe;d->descriptors=vk.bound_set;
    d->scissor=vk.emitted_scissor;
    memcpy(d->offsets,vk.dyn_off,sizeof d->offsets);
    memcpy(d->blend,vk.blend_color,sizeof d->blend);
    d->stencil[0]=vk.rs[D3DRS_STENCILREF]&255u;
    d->stencil[1]=vk.rs[D3DRS_STENCILMASK]&255u;
    d->stencil[2]=vk.rs[D3DRS_STENCILWRITEMASK]&255u;
    if(!constants)return; /* fixed-function UI stays at its original transform */
    FgHistory *h=&poses.history;
    if(h->current_n && h->current[h->current_n-1].offset==d->offsets[1])return;
    /* Mix all four fields and the pipeline in full words. */
    uint64_t id=((uint64_t)shader<<32)|vertices;
    id=(id^(id>>30))*UINT64_C(0xbf58476d1ce4e5b9);
    id^=((uint64_t)kind<<32)|count;
    id=(id^(id>>27))*UINT64_C(0x94d049bb133111eb);
    id^=(uint64_t)d->pipeline;
    id=(id^(id>>31))*UINT64_C(0x9e3779b97f4a7c15);
    id^=id>>29;
    fg_history_record(h,id,d->offsets[1],constants);
}
#include <stdatomic.h>
#include <stdio.h>
static _Atomic int replay_reason;
int dj_pose_reason(void){return atomic_load_explicit(&replay_reason,memory_order_relaxed);}
static int pose_prepare(int overlayActive) {
    ULONGLONG now=GetTickCount64();
    int continuous=poses.previous_ms && now-poses.previous_ms<=65;
    poses.previous_ms=now;
    int reason=0;
    if(!poses.enabled)reason=poses.interrupted?6:poses.reject?poses.reject:7;
    else if(!continuous)reason=8;
    else if(!dj_pose_allowed() || s_surface_lost || overlayActive)reason=1;
    else if(s_vk_wide_rings)reason=6;
    else if(s_upscale144 || s_filter144 || s_spatial34 || getenv("RECOMP_WINDOW_SHOT"))reason=9;
    else if(dj_movie_only7() && (!movie_ready7() || !poses.n))reason=15;
    else if(!(movie_ready7() && poses.n) && !sprites13.moving && !fg_history_ready(&poses.history))reason=poses.history.failed?6:!poses.history.current_n?10:!poses.history.moving?11:12;
    if(!reason && !pose_snapshot(poses.preserve,0))reason=13;
    if(poses.enabled){
        static ULONGLONG report;
        static unsigned frames,prepared,entries,found,safe,moving;
        ++frames;prepared+=!reason;
        entries+=poses.history.current_n;found+=poses.history.found;
        safe+=poses.history.paired;moving+=poses.history.moving;
        if(now-report>=2000){
            fprintf(stderr,"[POSE7] frames=%u prepared=%u entries=%u keys=%u safe=%u moving=%u last_reason=%d\n",
                    frames,prepared,entries,found,safe,moving,reason);
            frames=prepared=entries=found=safe=moving=0;report=now;
        }
    }
    atomic_store_explicit(&replay_reason,reason,memory_order_relaxed);
    if(reason)return 0;
    if(movie_ready7())movie_write7(0);
    else {
        if(sprites13.moving)sprite_write13(0);
        if(fg_history_ready(&poses.history))fg_history_write(&poses.history,vk.ubo.map,vk.ubo.size,1);
    }
    return 1;
}
/* Recorded midpoint offsets must remain immutable until slot recycling.
 * Reserve original palettes in unused space in the same ring slice. Never
 * call ring_take here: a flush could invalidate recorded state. */
static int pose_split9(void){
    FgHistory *h=&poses.history;
    if(sprites13.moving || movie_ready7() || h->failed || !h->moving || !h->current_n)return 0;
    const VkDeviceSize bytes=sizeof h->current[0].constants,align=vk.ubo_align;
    VkDeviceSize at=(vk.ubo.at+align-1)&~(align-1),end=vk.ubo.end;
    VkDeviceSize stride=(bytes+align-1)&~(align-1);
    if(at>end || end>vk.ubo.size || end>UINT32_MAX || h->moving>(end-at)/stride)return 0;
    unsigned counted=0;
    for(unsigned j=0;j<h->current_n;j++){
        const FgEntry *e=&h->current[j];
        if((j && e->offset<=h->current[j-1].offset) || e->offset<vk.ubo.begin ||
           (VkDeviceSize)e->offset+bytes>vk.ubo.at)return 0;
        counted+=e->paired && e->changed;
    }
    if(counted!=h->moving)return 0;
    unsigned j=0;
    for(unsigned i=0;i<poses.n;i++){
        const PoseDraw *d=&poses.draws[i];
        if(d->kind!=1 && d->kind!=2)continue;
        if(j && d->offsets[1]==h->current[j-1].offset)continue;
        if(j==h->current_n || d->offsets[1]!=h->current[j].offset)return 0;
        ++j;
    }
    if(j!=h->current_n)return 0;
    j=0;
    uint32_t original=0;
    for(unsigned i=0;i<poses.n;i++){
        PoseDraw *d=&poses.draws[i];
        if(d->kind!=1 && d->kind!=2)continue;
        if(!j || d->offsets[1]!=h->current[j-1].offset){
            const FgEntry *e=&h->current[j++];
            original=e->offset;
            if(e->paired && e->changed){
                memcpy(vk.ubo.map+at,e->constants,bytes);
                original=(uint32_t)at;
                at+=stride;
            }
        }
        d->offsets[1]=original;
    }
    vk.ubo.at=at;
    return 1;
}
static int pose_replay(void) {
    VkCommandBufferBeginInfo info={ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    info.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if(poses.split9){
        pose_commands9();
    }else{
        if(!movie_ready7()){
            if(sprites13.moving)sprite_write13(1);
            if(fg_history_ready(&poses.history))fg_history_write(&poses.history,vk.ubo.map,vk.ubo.size,0);
        }
        if(vkResetCommandPool(vk.dev,vk.pool,0)!=VK_SUCCESS)return 0;
    }
    if(vkBeginCommandBuffer(vk.cmd,&info)!=VK_SUCCESS ||
       vkBeginCommandBuffer(vk.cmd_up,&info)!=VK_SUCCESS)return 0;
    vk.frame_open=1;
    if(poses.split9)pose_order9();
    if(movie_ready7())movie_write7(1);
    if(!pose_snapshot(poses.preserve,1))return 0;
    pass_begin();
    const PoseDraw *last=NULL;
    int indexBound=0;
    for(unsigned i=0;i<poses.n;i++) {
        const PoseDraw *d=&poses.draws[i];
        if(!d->kind) {vkCmdClearAttachments(vk.cmd,d->count,d->clear,1,&d->rect);continue;}
        if(!last || last->pipeline!=d->pipeline)vkCmdBindPipeline(vk.cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,d->pipeline);
        if(!last || last->descriptors!=d->descriptors || memcmp(last->offsets,d->offsets,sizeof d->offsets))
            vkCmdBindDescriptorSets(vk.cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,vk.pl,0,1,&d->descriptors,3,d->offsets);
        if(!last || memcmp(&last->scissor,&d->scissor,sizeof d->scissor))vkCmdSetScissor(vk.cmd,0,1,&d->scissor);
        if(!last || memcmp(last->blend,d->blend,sizeof d->blend))vkCmdSetBlendConstants(vk.cmd,d->blend);
        if(!last || last->stencil[0]!=d->stencil[0])vkCmdSetStencilReference(vk.cmd,VK_STENCIL_FACE_FRONT_AND_BACK,d->stencil[0]);
        if(!last || last->stencil[1]!=d->stencil[1])vkCmdSetStencilCompareMask(vk.cmd,VK_STENCIL_FACE_FRONT_AND_BACK,d->stencil[1]);
        if(!last || last->stencil[2]!=d->stencil[2])vkCmdSetStencilWriteMask(vk.cmd,VK_STENCIL_FACE_FRONT_AND_BACK,d->stencil[2]);
        if(!last || d->vertex!=last->vertex)vkCmdBindVertexBuffers(vk.cmd,0,1,&vk.vtx.buf,&d->vertex);
        last=d;
        if(d->kind==1) {
            if(!indexBound){vkCmdBindIndexBuffer(vk.cmd,vk.idx.buf,0,VK_INDEX_TYPE_UINT16);indexBound=1;}
            vkCmdDrawIndexed(vk.cmd,d->count,1,(uint32_t)(d->index/2),0,0);
        } else if(d->kind==2)vkCmdDraw(vk.cmd,4,d->count,0,0);
        else vkCmdDraw(vk.cmd,d->count,1,0,0);
    }
    pass_end();
    return 1;
}
