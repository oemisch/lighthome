#include <assert.h>
#include "../main/zigbee_binding.h"

int main(void){
    lh_inventory_endpoints_t item={0};
    const uint8_t eps[]={1,2,242};
    const uint16_t clusters[]={0,1,3,6,8,0x300};
    uint8_t packed[1+sizeof(clusters)];
    memcpy(packed+1,clusters,sizeof(clusters));
    assert(lh_inventory_endpoints(&item,eps,3));
    assert(!lh_source_descriptor(&item,3,clusters,3,3,true));
    assert(!lh_source_descriptor(&item,1,NULL,0,1,true));
    assert(!lh_source_descriptor(&item,1,clusters,3,3,false));
    assert(!lh_source_descriptor(&item,1,clusters,4,2,true));
    assert(lh_source_descriptor(&item,1,clusters,3,0,true) && !item.selected);
    assert(lh_source_descriptor(&item,2,packed+1,3,3,true));
    assert(item.selected==2 && item.profile==7);
    assert(!lh_source_descriptor(&item,1,clusters,3,1,true));
    assert(lh_inventory_endpoints(&item,eps,3));
    assert(lh_source_descriptor(&item,1,clusters,3,1,true) && item.profile==1);
    assert(!lh_source_descriptor(&item,2,clusters,4,0,true));

    lh_inventory_query_t query={0};
    lh_group_request_t req={42,15,2,4,lh_inventory_begin(&query,0)};
    assert(!lh_group_response(&req,&query,1,43,2,15,4));
    assert(!lh_group_response(&req,&query,1,42,3,15,4));
    assert(!lh_group_response(&req,&query,1,42,2,16,4));
    assert(!lh_group_response(&req,&query,1,42,2,15,5));
    assert(!lh_group_response(&req,&query,15000000,42,2,15,4));
    uintptr_t token=lh_inventory_begin(&query,15000001);
    assert(!lh_group_response(&req,&query,15000002,42,2,15,4));
    req.token=token;
    assert(lh_group_response(&req,&query,15000003,42,2,15,4));
    assert(!lh_group_response(&req,&query,15000004,42,2,15,4));
}
