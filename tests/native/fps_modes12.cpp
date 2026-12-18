#include "../../src/hooks/graphics_model145.h"
#include <cassert>
int main(){
    using namespace graphics145;
    Draft d;
    d.defaults();d.accepted();
    for(int i=0;i<8;i++){
        auto previous=d.value;
        d.step(FPS,1);
        assert(!d.needs_restart() && d.dirty()==(i!=7));
        auto next=d.value;
        d.step(FPS,-1);
        assert(d.value==previous);
        d.step(FPS,1);
        assert(d.value==next);
        if(i==2)assert(d.value[FPS]==30 && d.value[MATRIX_REPLAY]==1);
        if(i==3)assert(d.value[FPS]==60 && d.value[MATRIX_REPLAY]==1);
    }
    assert(!d.dirty());
    d.load(FPS,60);d.load(MATRIX_REPLAY,1);
    for(int style=1;style<=3;style++){
        d.step(HUD_STYLE,1);
        assert(d.value[HUD_STYLE]==style%3);
        assert(d.value[MATRIX_REPLAY]==1 && d.value[FPS]==60);
    }
    d.step(FPS,-1);d.discard();assert(d.value[FPS]==60 && d.value[MATRIX_REPLAY]==1);
    d.defaults();assert(d.value[MATRIX_REPLAY]==0);
}
