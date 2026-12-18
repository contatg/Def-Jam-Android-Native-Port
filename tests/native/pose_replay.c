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
 struct { unsigned char *map; VkDeviceSize size,begin,at,end; } ubo;
 VkDeviceSize ubo_align;
 struct { unsigned char *map; } vtx;
} vk;
static int s_vk_wide_rings,s_surface_lost,s_upscale144,s_filter144,s_spatial34;

int dj_pose_allowed(void){return allowed;}
#define GetTickCount64() ((uint64_t)clock_ms)
static int resets9,commands9,orders9;
static void pose_commands9(void){++commands9;}
static void pose_order9(void){++orders9;}

#define vkResetCommandPool(...) (++resets9,0)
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
static int movie,ready,writes,menu13;
int dj_menu13(void){return menu13;}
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
 PairClock14 pc={0};
 assert(pair_delay14(&pc,100000000)==8333333);
 assert(pair_delay14(&pc,130000000)==15000000);
 assert(pair_delay14(&pc,162000000)==15250000);
 assert(pair_delay14(&pc,178000000)==8333333);
 assert(pair_delay14(&pc,268000000)==8333333);
 assert(pair_delay14(&pc,308000000)==16666666);
 assert(pair_delay14(&pc,308000000)==8333333);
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
 { float wide[FG_FLOATS]={0};
   fg_history_record(&h,1,16,wide);
   fg_history_finish(&h,1);
   for(unsigned i=0;i<FG_FLOATS;i++)if(i<48 || i>=736)wide[i]=1;
   fg_history_record(&h,1,16,wide);
   memcpy(memory+16,wide,sizeof wide);
   fg_history_write(&h,memory,sizeof memory,1);
   for(unsigned i=0;i<FG_FLOATS;i++){
     float z;memcpy(&z,memory+16+i*4,4);assert(z==wide[i]*.5f);
   }
   fg_history_write(&h,memory,sizeof memory,0);
   assert(!memcmp(memory+16,wide,sizeof wide));
   fg_history_finish(&h,0);
   unsigned before[]={1,1,2,1}, after[]={1,2,1,1,1};
   for(unsigned i=0;i<4;i++)fg_history_record(&h,before[i],16,c);
   fg_history_finish(&h,1);
   fg_history_record(&h,after[0],16,c);
   assert(!h.indexed && h.current[0].match==0);
   for(unsigned i=1;i<5;i++)fg_history_record(&h,after[i],16,c);
   assert(h.indexed && h.found==4 && h.current[1].match==2 &&
          h.current[2].match==1 && h.current[3].match==3);
   fg_history_finish(&h,0);
 }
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
 pose_reset();transfer_ok=1;
 vk.ubo.begin=0;vk.ubo.at=3100;vk.ubo.end=sizeof memory;vk.ubo_align=256;
 record(0,1);assert(!pose_prepare(0));fg_history_finish(&poses.history,1);
 record(1,1);pose_capture(1,0,0,3,1,3,c);
 assert(pose_prepare(0));assert(value()==.5f);
 vk.ubo.end=3200;assert(!pose_split9());assert(vk.ubo.at==3100&&poses.draws[1].offsets[1]==16);
 vk.ubo.end=sizeof memory;
 poses.draws[3].offsets[1]=24;assert(!pose_split9());poses.draws[3].offsets[1]=16;
 poses.split9=pose_split9();assert(poses.split9);
 assert(poses.draws[1].offsets[1]==3328 && poses.draws[3].offsets[1]==3328);
 assert(poses.draws[2].offsets[1]==16 && vk.ubo.at==6400);
 float copy9;memcpy(&copy9,memory+3328,4);assert(copy9==1.0f);
 int old_resets=resets9,old_clears=clears;
 assert(pose_replay() && value()==.5f && commands9==1 && orders9==1 && resets9==old_resets);
 assert(clears==old_clears+1);
 fg_history_finish(&poses.history,1);record(1.1f,1);assert(!poses.split9);
 assert(pose_prepare(0)&&pose_replay()&&resets9==old_resets+1);
 pose_reset();
 vk.ubo.begin=16384;vk.ubo.at=25600;vk.ubo.end=sizeof memory;
 for(int step=0;step<2;step++){
   clock_ms+=33;pose_begin();
   for(unsigned j=0;j<3;j++){
     c[0]=step?(j==1?99.f:1.f):0.f;
     vk.dyn_off[1]=16384+3072*j;
     memcpy(memory+vk.dyn_off[1],c,sizeof c);
     pose_capture(1,0,0,3,j+1,3,c);
     pose_capture(1,0,0,3,j+1,3,c);
   }
   if(!step){assert(!pose_prepare(0));fg_history_finish(&poses.history,1);}
 }
 assert(pose_prepare(0)&&poses.history.moving==2);
 poses.split9=pose_split9();assert(poses.split9 && vk.ubo.at==31744);
 for(unsigned j=0;j<3;j++){
   unsigned off=poses.draws[2*j].offsets[1];assert(off==poses.draws[2*j+1].offsets[1]);
   assert(off==(j==1?19456u:j==0?25600u:28672u));
   float original,mid;
   memcpy(&original,memory+off,4);memcpy(&mid,memory+16384+j*3072,4);
   assert(original==(j==1?99.f:1.f)&&mid==(j==1?99.f:.5f));
 }
 assert(pose_replay());
 vk.ubo.begin=0;vk.dyn_off[1]=16;
 pose_reset();movie=1;transfer_ok=1;record(1,1);assert(!pose_prepare(0));
 record(1,1);assert(!pose_prepare(0)&&dj_pose_reason()==15);
 ready=1;record(1,1);assert(pose_prepare(0)&&writes==1);assert(!pose_split9());assert(pose_replay()&&writes==3);
 pose_reset();movie=ready=0;menu13=1;vk.vtx.map=memory;
 unsigned char quad[4*28]={0};
 for(int n=0;n<4;n++){
   clock_ms+=16;pose_begin();
   float x=n==0?20.f:n==1?30.f:150.f;for(unsigned k=0;k<4;k++)memcpy(quad+k*28,&x,4);
   if(n==3){x+=5;memcpy(quad,&x,4);} /* sheared quad */
   memcpy(memory,quad,sizeof quad);pose_capture(3,0,0,4,0,0,NULL);
   sprite_capture13(quad,4,9,0);
   if(n==1){
      assert(pose_prepare(0)&&!pose_split9());memcpy(&x,memory,4);assert(x==25.f);
      assert(pose_replay());memcpy(&x,memory,4);assert(x==30.f);
   }else assert(!pose_prepare(0));
   fg_history_finish(&poses.history,1);
 }
 uint32_t aa=0xff000000,bb=0xfffcfcfc,mixed;
 for(unsigned phase=1;phase<=3;phase++){
   dj_mix13(&aa,&bb,&mixed,1,phase);assert(mixed==0xff000000u+phase*0x3f3f3fu);
 }
 pose_reset();return 0;
}
