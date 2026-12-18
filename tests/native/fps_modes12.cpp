#include "../../src/hooks/graphics_model145.h"
#include <cassert>
int main(){
 using namespace graphics145;
 Draft d;d.defaults();d.accepted();
 auto target=[&](){return output13(d.value[FPS],d.value[MATRIX_REPLAY]);};
 assert(target()==60);
 for(int expected:{120,30,60}){
   d.step(FPS,1);assert(target()==expected && !d.needs_restart());
   assert(d.value[MATRIX_REPLAY]==(expected!=30));
   assert(d.value[FPS]==(expected==120?60:30));
 }
 assert(!d.dirty());
 for(int expected:{30,120,60}){d.step(FPS,-1);assert(target()==expected);}
 d.step(FPS,1);d.accepted();d.step(FPS,1);d.discard();assert(target()==120);
 for(int n=1;n<=3;n++){d.step(HUD_STYLE,1);assert(target()==120&&d.value[HUD_STYLE]==n%3);}
 assert(output13(60,0)==60 && output13(60,1)==120 && output13(-1,0)==60);
}
