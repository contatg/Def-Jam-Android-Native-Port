// Host smoke test for the actual replay header. No Vulkan driver or title data.
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef uint64_t ULONGLONG,VkDeviceSize,VkPipeline,VkDescriptorSet;
typedef struct{unsigned aspectMask;} VkClearAttachment;
typedef struct{unsigned value;} VkClearRect,VkRect2D;
typedef struct{int type,flags;} VkCommandBufferBeginInfo;
enum {VK_IMAGE_ASPECT_COLOR_BIT=1,VK_IMAGE_ASPECT_DEPTH_BIT=2,VK_IMAGE_ASPECT_STENCIL_BIT=4,
      D3DRS_ZENABLE,D3DRS_STENCILENABLE,D3DRS_STENCILREF,D3DRS_STENCILMASK,D3DRS_STENCILWRITEMASK,
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
#define VK_SUCCESS 0
static int draws,clears,allowed=1,clock_ms=100;
static unsigned char memory[32768] __attribute__((aligned(16)));
static struct {
 int emitted_scissor_valid,retired_n,frame_open,rs[16];
 uint32_t dyn_off[3];float blend_color[4];
 VkRect2D emitted_scissor;VkPipeline bound_pipe;VkDescriptorSet bound_set;
 struct { unsigned char *map; unsigned size; } ubo;
} vk;
static int s_vk_wide_rings,s_surface_lost,s_upscale144,s_filter144,s_spatial34;

int dj_pose_allowed(void){return allowed;}
#define GetTickCount64() ((uint64_t)clock_ms)
#define vkResetCommandPool(...) 0
#define vkBeginCommandBuffer(cmd,info) ((info)->flags?0:1)
#define pass_begin() ((void)0)
#define pass_end() ((void)0)
#define vkCmdClearAttachments(...) (++clears)
#define vkCmdBindPipeline(...) ((void)0)
#define vkCmdBindDescriptorSets(...) ((void)0)
#define vkCmdSetScissor(...) ((void)0)
#define vkCmdSetBlendConstants(...) ((void)0)
#define vkCmdSetStencilReference(...) ((void)0)
#define vkCmdSetStencilCompareMask(...) ((void)0)
#define vkCmdSetStencilWriteMask(...) ((void)0)
#define vkCmdBindVertexBuffers(...) ((void)0)
#define vkCmdBindIndexBuffer(...) ((void)0)
#define vkCmdDrawIndexed(...) (++draws)
#define vkCmdDraw(...) (++draws)
static unsigned saved_mask,restored_mask;
static int transfer_ok=1;
static int pose_snapshot(unsigned bits,int restore){
 if(restore)restored_mask=bits;else saved_mask=bits;
 return !bits||transfer_ok;
}
#include "d3d8_video_mix.h"
static int movie,ready,writes;
int dj_movie_only7(void){return movie;}
static int movie_ready7(void){return ready;}
static void movie_write7(int restore){writes+=restore?2:1;}
#include "d3d8_pose_replay.h"
static float c[FG_FLOATS];
static void record(float x,int shader){
 VkClearRect r={0};VkClearAttachment a[]={{1},{2}};
 clock_ms+=16;pose_begin();pose_clear(a,2,&r);
 c[0]=x;memcpy(memory+16,c,sizeof c);vk.dyn_off[1]=16;
 pose_capture(1,0,0,3,shader,3,c);
 pose_capture(3,0,0,3,0,0,NULL);
}
static float value(void){float x;memcpy(&x,memory+16,4);return x;}
int main(void){
 float previous[16]={0},current[16]={0};
 for(unsigned lane=0;lane<16;lane++){
   current[lane]=1.25f;assert(fg_safe16(previous,current));
   current[lane]=2.f;assert(!fg_safe16(previous,current));
   current[lane]=NAN;assert(!fg_safe16(previous,current));
   current[lane]=-INFINITY;assert(!fg_safe16(previous,current));
   current[lane]=0;
 }
 unsigned rng=42;
 for(unsigned k=0;k<10000;k++){
   int safe=1;
   for(int j=0;j<16;j++){
     rng=rng*1664525u+1013904223u;
     float a=previous[j]=((int)(rng%5000)-2500)*.01f;
     float b=current[j]=a+((int)((rng>>16)%360)-180)*.01f;
     if(fabsf(b-a)>1.f+.25f*fmaxf(fabsf(a),fabsf(b)))safe=0;
   }
   assert(fg_safe16(previous,current)==safe);
 }
 vk.emitted_scissor_valid=1;vk.ubo.map=memory;vk.ubo.size=sizeof memory;
 record(0,1);assert(!pose_prepare(0));fg_history_finish(&poses.history,1);
 record(1,1);assert(pose_prepare(0));assert(value()==.5f);
 assert(pose_replay() && value()==1 && draws==2 && clears==1);
 fg_history_finish(&poses.history,1);
 clock_ms+=17;record(1.1f,1);assert(pose_prepare(0));assert(pose_replay());
 fg_history_finish(&poses.history,1);
 record(1.2f,2);assert(!pose_prepare(0));assert(dj_pose_reason()==11);
 record(99,1);assert(!pose_prepare(0));
 record(1.2f,1);vk.retired_n=1;assert(pose_prepare(0));assert(pose_replay());vk.retired_n=0;
 record(1.2f,1);allowed=0;assert(!pose_prepare(0));
 allowed=1;record(1.2f,1);clock_ms+=100;assert(!pose_prepare(0));assert(dj_pose_reason()==8);
 poses.interrupted=1;record(1.2f,1);assert(!pose_prepare(0));
 pose_reset();
 /* A loaded color buffer plus depth and stencil must survive both passes. */
 vk.rs[D3DRS_ZENABLE]=vk.rs[D3DRS_STENCILENABLE]=1;
 for(int i=0;i<3;i++){
   clock_ms+=48;pose_begin();
   c[0]=(float)i;c[767]=(float)i;memcpy(memory+16,c,sizeof c);
   pose_capture(1,0,0,3,7,3,c);
   assert(poses.preserve==7);
   if(i==0)assert(!pose_prepare(0));
   if(i==1){
     assert(pose_prepare(0)&&saved_mask==7&&value()==.5f);
     float last;memcpy(&last,memory+16+767*4,4);assert(last==.5f);
     assert(pose_replay()&&restored_mask==7&&value()==1);
   }
   if(i==2){transfer_ok=0;assert(!pose_prepare(0)&&dj_pose_reason()==13&&value()==2);}
   fg_history_finish(&poses.history,1);
 }
 pose_reset();
 FgHistory h={0};assert(fg_history_alloc(&h));
 for(unsigned i=0;i<5;i++){c[0]=(float)i;fg_history_record(&h,i,16+i*3072,c);}
 fg_history_finish(&h,1);
 for(unsigned i=1;i<5;i++){c[0]=(float)i+0.5f;fg_history_record(&h,i,16+(i-1)*3072,c);}
 assert(fg_history_ready(&h)&&h.paired==4);
 fg_history_write(&h,memory,sizeof memory,1);assert(value()==1.25f);
 fg_history_write(&h,memory,sizeof memory,0);assert(value()==1.5f);
 fg_history_free(&h);assert(fg_history_alloc(&h));
 for(unsigned i=0;i<32;i++){c[0]=i;fg_history_record(&h,i*2048u,16+i*3072,c);}
 fg_history_finish(&h,1);
 for(unsigned i=0;i<32;i++){
   unsigned j=(i+13)%32;c[0]=j+.25f;
   fg_history_record(&h,j*2048u,16+i*3072,c);
   assert(h.current[i].match==j);
 }
 assert(h.paired==32 && fg_history_ready(&h));
 fg_history_record(&h,13*2048u,16,c);assert(h.paired==32);
 fg_history_finish(&h,0);
 fg_history_record(&h,0,16,c);assert(!h.paired);
 fg_history_free(&h);
 assert(fg_history_alloc(&h));
 for(unsigned i=0;i<4;i++){c[0]=0;fg_history_record(&h,i,16+i*3072,c);}
 fg_history_finish(&h,1);
 for(unsigned i=0;i<4;i++){c[0]=i<2?1:99;fg_history_record(&h,i,16+i*3072,c);}
 assert(h.paired==2 && fg_history_ready(&h));
 memset(memory,0,sizeof memory);fg_history_write(&h,memory,sizeof memory,1);
 float unsafe;memcpy(&unsafe,memory+16+2*3072,4);assert(unsafe==0 && value()==.5f);
 fg_history_free(&h);
 static uint8_t a[DJ_MOVIE_BYTES],b[DJ_MOVIE_BYTES];
 assert(!dj_same_shot(a,b,0));memset(a,20,sizeof a);assert(dj_same_shot(a,b,0));
 memset(a,220,sizeof a);assert(!dj_same_shot(a,b,1));
 uint8_t dark[]={16,128,16,128},light[]={235,128,235,128},uyvy[]={128,16,128,235};
 uint32_t pixels[2];
 dj_video_row(uyvy,NULL,pixels,2,1);assert(pixels[0]==0xff000000u && pixels[1]==0xffffffffu);
 dj_video_row(dark,light,pixels,2,0);assert(pixels[0]==0xff7f7f7fu && pixels[0]==pixels[1]);
 pose_reset();movie=1;transfer_ok=1;record(1,1);assert(!pose_prepare(0));
 record(1,1);assert(!pose_prepare(0)&&dj_pose_reason()==15);
 ready=1;record(1,1);assert(pose_prepare(0)&&writes==1);assert(pose_replay()&&writes==3);
 pose_reset();return 0;
}
