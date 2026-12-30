#include "../main/motion_sink.h"
#include <assert.h>

int main(void){
    lh_sink_plan_t p={0};
    uint8_t wire[35]={0};
    assert(!lh_sink_take(&p,wire,1,7,0));
    assert(!lh_sink_prepare(&p,wire,1,7,0,1,false,false));
    assert(!lh_sink_prepare(&p,wire,1,7,0,2,true,false));
    assert(!lh_sink_prepare(&p,wire,1,7,0,1,true,true));
    assert(!lh_sink_prepare(&p,wire,1,0xffff,0,1,true,false));
    for(unsigned i=0;i<34;i++){
        assert(lh_sink_prepare(&p,wire,1,7,0,1,true,false));
        wire[i]++;
        assert(!lh_sink_take(&p,wire,1,7,1));
        wire[i]--;
        assert(!lh_sink_take(&p,wire,1,7,2));
    }
    assert(lh_sink_prepare(&p,wire,1,7,0,1,true,false));
    assert(!lh_sink_take(&p,wire,2,7,1));
    assert(lh_sink_prepare(&p,wire,1,7,0,1,true,false));
    assert(!lh_sink_take(&p,wire,1,8,1));
    assert(lh_sink_prepare(&p,wire,1,7,0,1,true,false));
    assert(!lh_sink_take(&p,wire,1,7,12000000));
    assert(lh_sink_prepare(&p,wire,1,7,0,1,true,false));
    assert(lh_sink_take(&p,wire,1,7,11999999));
    assert(!lh_sink_take(&p,wire,1,7,11999999));
}
