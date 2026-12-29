#pragma once
#include "zigbee_inventory.h"

// ZDO puts the output cluster list directly after the input list. The array
// can be unaligned on the C5.
static inline bool lh_source_descriptor(lh_inventory_endpoints_t *item,uint8_t ep,
                                        const void *clusters,uint8_t inputs,uint8_t outputs,
                                        bool lighting_profile){
    if(!ep || !memchr(item->list,ep,item->count) || ((inputs || outputs) && !clusters))return false;
    uint8_t mask=0;
    for(unsigned i=0;i<(unsigned)inputs+outputs;i++){
        uint16_t id;
        memcpy(&id,(const uint8_t *)clusters+2*i,sizeof(id));
        if(i<inputs){
            // A switchable server anywhere on this device is ambiguous.
            if(id==0x0006)return false;
        }else if(id==0x0006)mask|=1;
        else if(id==0x0008)mask|=2;
        else if(id==0x0300)mask|=4;
    }
    if(!(mask&1))return true;
    if(!lighting_profile || item->selected)return false;
    item->selected=ep;
    item->profile=mask;
    return true;
}

typedef struct {
    uint16_t address,group;
    uint8_t endpoint,tsn;
    uintptr_t token;
} lh_group_request_t;

// The ZCL callback carries no user context. Match the peer, endpoint,
// group and SDK transaction number in addition to the local request lifetime.
static inline bool lh_group_response(const lh_group_request_t *request,lh_inventory_query_t *query,
                                     int64_t now,uint16_t address,uint8_t endpoint,
                                     uint16_t group,uint8_t tsn){
    return request->group && request->address==address && request->endpoint==endpoint &&
        request->group==group && request->tsn==tsn && lh_inventory_finish(query,now,request->token);
}
