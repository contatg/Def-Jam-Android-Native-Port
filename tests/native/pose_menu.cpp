#include "src/hooks/graphics_model145.h"
#include <cassert>
using namespace graphics145;
int main(){
 Draft d;d.defaults();d.accepted();
 auto target=[&](){return output13(d.value[FPS],d.value[MATRIX_REPLAY]);};
 assert(target()==60);
 d.step(FPS,-1);assert(target()==30 && !d.value[MATRIX_REPLAY]);
 d.discard();assert(target()==60 && !d.dirty());
 for(int i: {1,2,0}) {d.step(HUD_STYLE,1);assert(d.value[HUD_STYLE]==i&&!d.needs_restart());}
 d.step(HUD_STYLE,-1);assert(d.value[HUD_STYLE]==2);d.discard();assert(!d.dirty());
 assert(sanitized(HUD_STYLE,3)==0);
 assert(rows()[MATRIX_REPLAY].page==rows()[FPS].page);
 assert(sanitized(SCALE,320)==320 && sanitized(SCALE,360)==360);
 for(int h:{360,480,720,1080}){d.value[SCALE]=h;d.preset(1);assert(d.value[SCALE]==h);}
 for(int i=0;i<3;i++)for(int p=0;p<3;p++)for(int h=0;h<2;h++){
 int state=h|(p<<1)|(i<<3)|256|512|(17<<12);
 int layout=state&0x1e;
 assert(((layout>>3)&3)==i&&((layout>>1)&3)==p&&(state&1)==h&&(state>>12)==17);
 }
 for(int p=0;p<4;p++){int n=0;for(int i=0;i<COUNT;i++)if(rows()[i].page==p)n++;assert(n>0);}
}
