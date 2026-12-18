#include "platform/android_hitch.h"
#include "platform/android_power25.h"

#if defined(__ANDROID__)
#include <jni.h>
#include "d3d8_present.h"
#include "android_frame_pacer.h"
#include "android_input_mode.h"
#include "platform/android_sched.h"
#include "platform/android_thread_policy.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <stdio.h>
JNIEXPORT void JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeSetOnlineArtRoot(JNIEnv *env,jclass cls,jstring path) {
    (void)cls;if(!path)return;
    const char *root=(*env)->GetStringUTFChars(env,path,NULL);if(!root)return;
    if(root[0]=='/')setenv("DEFJAM_ONLINE_ART",root,1);
    (*env)->ReleaseStringUTFChars(env,path,root);
}
extern void graphics145_request(void);
extern int graphics145_android_state(int,int);
JNIEXPORT void JNICALL Java_org_defjamffny_android_DefJamActivity_nativeOpenPort145(JNIEnv *env,jclass cls){(void)env;(void)cls;graphics145_request();}
JNIEXPORT jint JNICALL Java_org_defjamffny_android_DefJamActivity_nativeGraphicsState145(JNIEnv *env,jclass cls,jint legacy,jint language){(void)env;(void)cls;return graphics145_android_state(legacy,language);}
static _Atomic int s_frame_limit = -1; /* live override only; -1 delegates to VKSCHED */
static _Atomic int s_module = -1;
static _Atomic int s_guest_cores;
static _Atomic int s_menu_hint;
static _Atomic int s_match_menu;
static _Atomic uint64_t s_fight_step_ns;
static uint64_t input_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void defjam_android_note_fight_step(void) {
    atomic_store(&s_fight_step_ns, input_now_ns());
    defjam_monitor_fight_step();
}
static int recent_fight_step(void) {
    uint64_t last = atomic_load(&s_fight_step_ns), now = input_now_ns();
    return last && now >= last && now - last < 250000000ull;
}
void defjam_android_note_pause_menu(unsigned object, unsigned state) {
    int menu = defjam_pause_menu_active(state);
    if (atomic_exchange(&s_match_menu, menu) != menu)
        fprintf(stderr, "[ANDROID-INPUT] pause menu %d object=0x%X state=%u\n", menu, object, state);
}
static _Atomic int s_stable_module = -1;
extern int pc_ui_overlay_open(void);
extern int pc_ui_online_open(void);
extern int pc_ui_online_button(int button, int down);

JNIEXPORT jboolean JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeOnlineMenuButton(JNIEnv *env, jclass type, jint button, jboolean down)
{
    (void)env; (void)type;
    return pc_ui_online_button(button, down == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}

void defjam_android_note_module(int type) {
    if (type >= 0 && atomic_exchange(&s_stable_module, type) != type) {
        atomic_store(&s_menu_hint, 0);
        atomic_store(&s_fight_step_ns, 0);
    }
    atomic_store(&s_module, type);
}
void defjam_android_note_frontend_call(const char *text) {
    int hint = defjam_frontend_input_hint(text);
    if (hint >= 0) {
        int menu = !hint;
        if (menu) atomic_store(&s_fight_step_ns, 0);
        if (atomic_exchange(&s_menu_hint, menu) != menu)
            fprintf(stderr, "[ANDROID-INPUT] %s controls after %.170s\n", menu ? "menu" : "fight", text);
    }
}
void defjam_android_note_guest_cores(int count) { atomic_store(&s_guest_cores, count); }

JNIEXPORT jint JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeGetInputMode(JNIEnv *env, jclass type)
{
    int module;
    (void)env; (void)type;
    if (pc_ui_online_open()) return 3;
    if (pc_ui_overlay_open()) return 2;
    module = atomic_load(&s_module);
    int hint = atomic_load(&s_menu_hint), paused = atomic_load(&s_match_menu);
    int active = recent_fight_step();
    int mode = defjam_input_mode_with_fight_step(module, hint, 0, paused, active);
    static _Atomic int reported = -1;
    if (atomic_exchange(&reported, mode) != mode)
        fprintf(stderr, "[ANDROID-INPUT] layout=%d module=%d hint=%d pause=%d live_step=%d\n",
                mode, module, hint, paused, active);
    return mode;
}
JNIEXPORT jint JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeGetNativeCoreCount(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    return defjam_android_native_core_count();
}
JNIEXPORT jint JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeGetGuestCoreCount(JNIEnv *env, jclass type)
{
    (void)env; (void)type;
    return atomic_load(&s_guest_cores);
}

/* Native game-module context: generated images are disabled in menus/overlays. */
int defjam_android_framegen_allowed(void)
{
    int module=atomic_load(&s_module), fps=atomic_load(&s_frame_limit);
    if(fps<0)fps=defjam_frame_limit_value(getenv("DEFJAM_FPS_LIMIT"));
    return defjam_input_mode_with_fight_step(module, atomic_load(&s_menu_hint), pc_ui_overlay_open(), atomic_load(&s_match_menu), recent_fight_step()) == 1 && fps>=60;
}
int defjam_android_framegen_limit(void)
{
    int fps=atomic_load(&s_frame_limit);
    return fps<0?defjam_frame_limit_value(getenv("DEFJAM_FPS_LIMIT")):fps;
}

static _Atomic int s_generated_millifps;
void defjam_android_report_framegen(int generated)
{
    static uint64_t first, frames;
    struct timespec ts; uint64_t now;
    if(clock_gettime(CLOCK_MONOTONIC,&ts)!=0)return;
    now=(uint64_t)ts.tv_sec*1000000000ull+ts.tv_nsec;
    frames+=generated!=0;
    if(!first){first=now;frames=0;return;}
    if(now-first>=2000000000ull){
        int value=(int)(frames*1000000000000ull/(now-first));
        atomic_store(&s_generated_millifps,value);
        if(value)fprintf(stderr,"[FRAMEGEN] %.1f additional generated FPS; base FPS counted separately\n",(double)value/1000.0);
        frames=0;first=now;
    }
}
JNIEXPORT jfloat JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeGetGeneratedFps(JNIEnv *env,jclass type)
{
    (void)env;(void)type;return (jfloat)atomic_load(&s_generated_millifps)/1000.0f;
}

static void android_cpu_report(uint64_t now, int cap)
{
    extern void nv2a_android_vertex_stats_report(void);
    static uint64_t last_wall, last_cpu;
    struct timespec cpu;
    uint64_t ns;
    if (last_wall && now - last_wall < 2000000000ull) return;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) != 0) return;
    nv2a_android_vertex_stats_report();
    ns = (uint64_t)cpu.tv_sec * 1000000000ull + cpu.tv_nsec;
    if (last_wall && now > last_wall && ns >= last_cpu)
        fprintf(stderr, "[ANDROID-CPU] process %.2f core-equivalents; guest-main allowed %d CPU(s); cap %d FPS; aggregate includes renderer/audio\n",
                (double)(ns - last_cpu) / (double)(now - last_wall), atomic_load(&s_guest_cores), cap);
    last_wall = now; last_cpu = ns;
}

JNIEXPORT void JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeSetFrameLimit(JNIEnv *env, jclass type, jint fps)
{
    (void)env; (void)type;
    atomic_store(&s_frame_limit, fps >= 30 && fps <= 165 ? fps : 0);
}

extern int netplay_active(void);
static _Atomic int target13;
void defjam_android_pace_present(void)
{
    static uint64_t next;
    static int previous = -1;
    struct timespec now, wait;
    int fps=atomic_load(&s_frame_limit);
    int combat138=defjam_android_combat_active();
    if(fps<0)fps=defjam_sched_limit(combat138);
    else fps=defjam_sched_apply_limit138(fps,combat138);
    int out=atomic_load(&target13);
    if(out && !netplay_active()){
        int requested=out==30 || (out==60 && combat138)?30:60;
        fps=defjam_sched_apply_limit138(requested,combat138);
    }
    defjam_power25_work_end(fps);
    if (fps != previous) {
        next = 0; previous = fps;
        fprintf(stderr, "[ANDROID] frame pacing %d FPS (0=original)\n", fps);
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;
    android_cpu_report((uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec, fps);
    if (!fps) { next = 0; return; }
    uint64_t current = (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
    uint64_t deadline = defjam_frame_deadline_ns(current, next, fps);
    unsigned pace123=dj_trace(DJ_PACE);
    while (current < deadline) {
        wait.tv_sec = (time_t)(deadline / 1000000000ull); wait.tv_nsec = (long)(deadline % 1000000000ull);
        int result = clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&wait,NULL);
        int sleep_errno = result; /* POSIX returns the error number directly. */
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) { next = 0; dj_trace_end(pace123); return; }
        current = (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
        if (result && sleep_errno != EINTR) { next = 0; dj_trace_end(pace123); return; }
    }
    dj_trace_end(pace123);
    next = defjam_frame_next_ns(deadline, current, fps);
}

int defjam_android_combat_active(void) {
    return defjam_input_mode_with_fight_step(atomic_load(&s_module),atomic_load(&s_menu_hint),
        pc_ui_overlay_open(),atomic_load(&s_match_menu),recent_fight_step())==1;
}
void defjam_android_present_observed(uint64_t present_ns,int accepted) {
    if(!accepted)return;
    defjam_perf138_frame();
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return;
    int combat=defjam_android_combat_active();
    defjam_power25_present((uint64_t)t.tv_sec*1000000000ull+t.tv_nsec,combat,defjam_sched_limit(combat));
    defjam_monitor_frame((uint64_t)t.tv_sec*1000000000ull+t.tv_nsec,combat,defjam_sched_limit(combat),present_ns);
}
// Only the render thread records output. Keep simulation and power telemetry at source rate.

static _Atomic int pose_enabled, pose_millihz, pose_blocked, pose_output, pose_source;
static _Atomic uint64_t pose_last_present;
void dj_pose_enable(int on) { atomic_store(&pose_enabled,on); }
void dj_output13(int out){
    atomic_store(&target13,out);
    dj_pose_enable(out>30);
}
static _Atomic uint64_t movie_stamp7;
static int movie_active7(void){
    uint64_t stamp=atomic_load(&movie_stamp7),now=input_now_ns();
    return stamp && now>=stamp && now-stamp<100000000ull;
}
/* A match module can stay loaded during intros and cutscenes. Only live
 * fight ticks may raise presentation above 60. Leave input and netplay alone. */
static int live_fight15(void){
    return recent_fight_step() && !atomic_load(&s_match_menu) &&
           !pc_ui_overlay_open() && !pc_ui_online_open();
}
static int pose_fight15(void){
    return atomic_load(&target13)==120 ? live_fight15() : defjam_android_combat_active();
}
int dj_movie_note(void){
    if(!atomic_load(&pose_enabled)||atomic_load(&pose_blocked)||netplay_active()||
       pose_fight15()||pc_ui_overlay_open())return 0;
    atomic_store(&movie_stamp7,input_now_ns());
    return 1;
}
int dj_movie_only7(void){return !pose_fight15() && movie_active7();}
int dj_menu13(void){return !defjam_android_combat_active() && !movie_active7();}
static int pose_requested(void) {
    if(!atomic_load(&pose_enabled) || atomic_load(&pose_blocked) || pc_ui_overlay_open())return 0;
    /* Online interpolation is render-only. The fight tick excludes rollback
     * re-simulation. Never change the original lockstep frame limiter. */
    if(netplay_active())return atomic_load(&target13)==120 && live_fight15() && !movie_active7();
    return movie_active7() ? !pose_fight15() : pose_fight15();
}
static int pose_target(void){
    return atomic_load(&target13)==120 && live_fight15() && !movie_active7()?120:60;
}
int dj_movie_steps13(void){
    return 2; /* 30 Hz video -> 60 Hz even with 120 selected */
}
int dj_pose_allowed(void) {
    if(!pose_requested())return 0;
    int hz=pose_target();
    return atomic_load(&pose_millihz)>=hz*1000-1000;
}
/* Only spend slack before an early midpoint. The existing source limiter
 * remains responsible for original frames and simulation timing. */
uint64_t dj_clock14(void){return input_now_ns();}
void dj_wait_midpoint7(void) {
    if(netplay_active())return; /* Never sleep the network path for a midpoint. */
    uint64_t last=atomic_load(&pose_last_present),now=input_now_ns();
    int hz=pose_target();
    if(!last || now<=last || !hz)return;
    uint64_t due=last+1000000000ull/(unsigned)hz;
    if(now>=due)return;
    struct timespec t={(time_t)(due/1000000000ull),(long)(due%1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&t,NULL);
}

void dj_pose_present(int middle) {
    static uint64_t start;
    static unsigned frames,extra;
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts))return;
    uint64_t now=(uint64_t)ts.tv_sec*1000000000ull+ts.tv_nsec;
    uint64_t prior=atomic_exchange(&pose_last_present,now);
    static uint64_t window9,peak9;
    static unsigned originals9,mids9,gaps9;
    static int combat9;
    int fight9=pose_fight15()!=0;
    if(combat9!=fight9)start=0;
    if(!prior || now<=prior || now-prior>1000000000ull || combat9!=fight9 || !window9){
        window9=now;combat9=fight9;originals9=mids9=gaps9=0;peak9=0;
    }else{
        uint64_t gap=now-prior;
        if(gap>peak9)peak9=gap;
        gaps9+=gap>25000000ull;
        if(middle)++mids9;else ++originals9;
        if(now-window9>=2000000000ull){
            double sec=(double)(now-window9)*1e-9;
            fprintf(stderr,"[FPS17] combat=%d online=%d seconds=%.3f originals=%u midpoints=%u output_fps=%.2f gaps_gt25ms=%u max_gap_ms=%.2f\n",
                combat9,netplay_active()!=0,sec,originals9,mids9,(originals9+mids9)/sec,gaps9,(double)peak9*1e-6);
            window9=now;originals9=mids9=gaps9=0;peak9=0;
        }
    }
    if(!start || now-start>1000000000ull){
        start=now;frames=extra=0;atomic_store(&pose_output,0);atomic_store(&pose_source,0);return;
    }
    ++frames;extra+=middle!=0;
    if(now-start>=400000000ull){
        atomic_store(&pose_source,(int)((frames-extra)*1000000000000ull/(now-start)));
        atomic_store(&pose_output,(int)(frames*1000000000000ull/(now-start)));
        frames=extra=0;start=now;
    }
}
JNIEXPORT void JNICALL Java_org_defjamffny_android_DefJamActivity_nativePowerDisplay25(JNIEnv *env,jclass cls,jint req,jint milli,jint mode,jint sustained){
    (void)env;(void)cls;atomic_store(&pose_millihz,milli);
    defjam_power25_display_observed(req,milli,mode,sustained);
}
JNIEXPORT jint JNICALL Java_org_defjamffny_android_DefJamActivity_nativePowerState25(JNIEnv *env,jclass cls){
    (void)env;(void)cls;int base=defjam_power25_ui();
    int target=pose_requested()?pose_target():0;
    if(atomic_load(&target13)==120 && !atomic_load(&pose_blocked))target=pose_target();
    return target?((1<<20)|(1<<21)|2|(target<<8)|(base&1)):base;
}
JNIEXPORT jfloatArray JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeFrameStats(JNIEnv *env,jclass cls) {
    (void)cls;float values[10]={0};defjam_monitor_hud(values);
    uint64_t last=atomic_load(&pose_last_present),now=input_now_ns();
    if(last && now>=last && now-last<1000000000ull){
        if(values[0]<=0 || atomic_load(&pose_output)>0)values[0]=atomic_load(&pose_source)/1000.f;
        if(atomic_load(&pose_enabled))values[8]=atomic_load(&pose_output)/1000.f;
    }
    if(atomic_load(&pose_enabled)){
        extern int dj_pose_reason(void);
        values[7]=dj_pose_reason();
        values[9]=!pose_requested()?1:!pose_target()?2:!dj_pose_allowed()?3:values[8]>0?5:4;
    }
    jfloatArray result=(*env)->NewFloatArray(env,10);
    if(result)(*env)->SetFloatArrayRegion(env,result,0,10,values);
    return result;
}
JNIEXPORT void JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeMonitorState(JNIEnv *env,jclass cls,jboolean paused,jint thermal) {
    atomic_store(&pose_blocked,paused==JNI_TRUE || thermal>=3);
    defjam_power25_paused(paused==JNI_TRUE);
    (void)env;(void)cls;defjam_monitor_pause(paused==JNI_TRUE);defjam_monitor_thermal(thermal);
}

JNIEXPORT jfloat JNICALL
Java_org_defjamffny_android_DefJamActivity_nativeGetFps(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
    return (jfloat)d3d8_present_fps();
}

JNIEXPORT void JNICALL Java_org_defjamffny_android_DefJamActivity_nativeRuntimeStats(JNIEnv *env,jclass cls,jlong count,jlong ms,jlong bytes){
    (void)env;(void)cls;defjam_trace_runtime(count,ms,bytes);
}


JNIEXPORT void JNICALL Java_org_defjamffny_android_DefJamActivity_nativeTouchSticks(JNIEnv *env,jclass cls,jint lx,jint ly,jint rx,jint ry){
    (void)env;(void)cls;
    extern void xbox_HostInputTouchSticks(int,int,int,int);
    xbox_HostInputTouchSticks(lx,ly,rx,ry);
}
#endif
