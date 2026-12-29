#include "../main/zigbee_inventory.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    uint8_t ieee[8]={8,7,6,5,4,3,2,1};char text[17];
    assert(lh_zigbee_inventory_identity(ieee,text));
    assert(!strcmp(text,"0102030405060708"));
    memset(ieee,0,8);assert(!lh_zigbee_inventory_identity(ieee,text));
    memset(ieee,255,8);assert(!lh_zigbee_inventory_identity(ieee,text));
    ieee[1]=0x42;assert(lh_zigbee_inventory_identity(ieee,text));
    assert(!strcmp(text,"ffffffffffff42ff"));
    lh_join_window_t w={.until_us=60};
    lh_join_observe(&w,60,1,ieee);assert(!w.address);
    lh_join_observe(&w,1,2,ieee);lh_join_observe(&w,2,2,ieee);
    assert(w.address==2&&!w.ambiguous);
    lh_join_observe(&w,3,3,ieee);assert(w.ambiguous);
    w=(lh_join_window_t){.until_us=60};
    lh_join_observe(&w,1,2,ieee);ieee[0]^=1;lh_join_observe(&w,2,2,ieee);
    assert(w.ambiguous);
    w=(lh_join_window_t){.until_us=60000002,.revision=8};
    assert(lh_join_remaining(&w,2)==60000 && lh_join_remaining(&w,60000001)==1);
    assert(!lh_join_remaining(&w,60000002));
    assert(lh_join_result(&w,8,NULL)==LH_JOIN_EMPTY);
    lh_join_observe(&w,3,7,ieee);
    assert(lh_join_result(&w,7,ieee)==LH_JOIN_NONE);
    assert(lh_join_result(&w,8,NULL)==LH_JOIN_UNRESOLVED);
    assert(lh_join_result(&w,8,ieee)==LH_JOIN_ONE);
    ieee[1]^=1;
    assert(lh_join_result(&w,8,ieee)==LH_JOIN_UNRESOLVED);
    lh_join_observe(&w,4,7,ieee);
    assert(lh_join_result(&w,8,ieee)==LH_JOIN_AMBIGUOUS);
    w.revision=0;
    assert(lh_join_result(&w,0,ieee)==LH_JOIN_NONE);
    lh_inventory_endpoints_t endpoints={0};
    assert(!lh_inventory_endpoints(&endpoints,(uint8_t[]){242},1));
    assert(!lh_inventory_endpoints(&endpoints,(uint8_t[]){1,1},2));
    assert(!lh_inventory_endpoints(&endpoints,(uint8_t[]){0,1},2));
    assert(!lh_inventory_endpoints(&endpoints,(uint8_t[]){1,241},2));
    assert(!lh_inventory_endpoints(&endpoints,(uint8_t[]){1,242,242},3));
    assert(!lh_inventory_endpoints(&endpoints,(uint8_t[]){1},18));
    assert(lh_inventory_endpoints(&endpoints,(uint8_t[]){1,2,242},3) && endpoints.count==2);
    assert(!lh_inventory_descriptor(&endpoints,9,true,true,true));
    assert(!lh_inventory_descriptor(&endpoints,1,true,false,true));
    assert(lh_inventory_descriptor(&endpoints,2,false,false,false) && !endpoints.selected);
    assert(lh_inventory_descriptor(&endpoints,1,true,true,true) && endpoints.profile==4);
    assert(!lh_inventory_descriptor(&endpoints,2,true,true,false));
    assert(lh_inventory_endpoints(&endpoints,(uint8_t[]){240},1) && !endpoints.selected);
    assert(lh_inventory_descriptor(&endpoints,240,true,true,false) && endpoints.profile==2);
    assert(lh_inventory_endpoints(&endpoints,(uint8_t[]){1},1));
    assert(lh_inventory_descriptor(&endpoints,1,true,false,false) && endpoints.profile==3);
    lh_inventory_query_t q={0};
    uintptr_t older=lh_inventory_begin(&q,1);assert(older);
    assert(!lh_inventory_begin(&q,2));
    assert(!lh_inventory_finish(&q,15000001,older));
    uintptr_t newer=lh_inventory_begin(&q,15000002);assert(newer&&newer!=older);
    assert(!lh_inventory_finish(&q,15000003,older));
    assert(lh_inventory_finish(&q,15000004,newer));
    assert(!lh_inventory_finish(&q,15000005,newer));
    puts("Zigbee identity byte order and invalid address rejection passed");
}
