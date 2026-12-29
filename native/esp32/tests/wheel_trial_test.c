#include <assert.h>
#include <stdio.h>
#include "wheel_trial_policy.h"

int main(void) {
    lh_wheel_trial_t t={0};
    const uint64_t rev=UINT64_C(0x100000005),node=UINT64_C(0x20100000007);
    assert(!lh_trial_arm(&t,0,true,rev,node,1));
    for (unsigned action=0;action<=14;action++) {
        for (unsigned profile=0;profile<=4;profile++) {
            for (unsigned pos=0;pos<=3;pos++) {
                lh_trial_bind(&t,action,profile,pos,rev,node);
                assert(lh_trial_arm(&t,0,true,rev,node,1)==(action==9 && profile==1 && pos==3));
            }
        }
    }
    lh_trial_bind(&t,9,1,3,rev,node);
    assert(!lh_trial_arm(&t,1,true,rev,node,0));
    assert(!lh_trial_arm(&t,1,true,rev,node,4));
    assert(!lh_trial_arm(&t,1,true,5,node,1));
    assert(!lh_trial_arm(&t,1,true,rev,7,1));
    assert(!lh_trial_arm(&t,1,false,rev,node,1));
    assert(!lh_trial_arm(&t,INT64_MAX,true,rev,node,1));
    assert(lh_trial_arm(&t,1,true,rev,node,3));
    uint32_t first=lh_trial_check(&t,1,true,rev,node,3);
    assert(first && lh_trial_remaining(&t,1,true)==75000);
    assert(!lh_trial_check(&t,2,true,rev,node,2));
    assert(!lh_trial_check(&t,2,true,5,node,3));
    assert(!lh_trial_check(&t,2,true,rev,7,3));
    assert(!lh_trial_arm(&t,50000000,true,rev,node,3));
    assert(!lh_trial_arm(&t,60000000,true,rev,node,2));
    assert(lh_trial_check(&t,75000000,true,rev,node,3)==first);
    assert(lh_trial_remaining(&t,75000000,true)==1);
    assert(!lh_trial_check(&t,75000001,true,rev,node,3));
    assert(!t.position && !t.until);
    assert(lh_trial_arm(&t,75000002,true,rev,node,3));
    uint32_t second=lh_trial_check(&t,75000002,true,rev,node,3);
    assert(second && second!=first);
    lh_trial_cancel(&t);
    assert(!lh_trial_check(&t,75000002,true,rev,node,3));
    assert(lh_trial_arm(&t,75000002,true,rev,node,3));
    assert(lh_trial_check(&t,75000002,true,rev,node,3)!=second);
    lh_trial_bind(&t,9,1,3,rev,node);
    assert(!lh_trial_check(&t,75000003,true,rev,node,3));
    assert(lh_trial_healthy(true,false,true,true,1,0));
    bool lost[]={
        lh_trial_healthy(false,false,true,true,1,0),
        lh_trial_healthy(true,true,true,true,1,0),
        lh_trial_healthy(true,false,false,true,1,0),
        lh_trial_healthy(true,false,true,false,1,0),
        lh_trial_healthy(true,false,true,true,0,0),
        lh_trial_healthy(true,false,true,true,3,0),
        lh_trial_healthy(true,false,true,true,1,1),
    };
    for (unsigned i=0;i<sizeof(lost)/sizeof(*lost);i++) {
        assert(lh_trial_arm(&t,100,true,rev,node,2));
        assert(!lh_trial_check(&t,101,lost[i],rev,node,2));
        assert(!lh_trial_check(&t,102,true,rev,node,2));
    }
    t.generation=UINT32_MAX;
    assert(!lh_trial_arm(&t,100,true,rev,node,2));
    puts("Wheel trial: binding, health, stale grants, cancellation and 75-second expiry passed");
}
