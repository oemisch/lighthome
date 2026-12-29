#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// SDK addresses are LSB first; topology stores human-readable MSB first.
static inline bool lh_zigbee_inventory_identity(const uint8_t ieee[8], char text[17])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t any=0, all=255;
    for (size_t i=0;i<8;i++) {
        uint8_t byte=ieee[7-i];
        any|=byte; all&=byte;
        text[i*2]=hex[byte>>4]; text[i*2+1]=hex[byte&15];
    }
    text[16]=0;
    return any!=0 && all!=255;
}

// Volatile evidence for one explicitly opened admission window. A device
// announcement can also be a rejoin, so never activate the result directly.
#include <string.h>
typedef struct {
    int64_t until_us;
    uint64_t revision; // zero denotes a local console window
    uint16_t address;
    uint8_t ieee[8];
    bool ambiguous;
} lh_join_window_t;

// Keep short addresses and hardware identifiers out of status responses.
typedef enum {LH_JOIN_NONE,LH_JOIN_EMPTY,LH_JOIN_ONE,LH_JOIN_AMBIGUOUS,LH_JOIN_UNRESOLVED} lh_join_result_t;
static inline uint32_t lh_join_remaining(const lh_join_window_t *window,int64_t now){
    if(now<0 || now>=window->until_us)return 0;
    return (uint32_t)((window->until_us-now-1)/1000+1);
}
static inline lh_join_result_t lh_join_result(const lh_join_window_t *window,uint64_t revision,
                                             const uint8_t *resolved){
    if(!revision || window->revision!=revision)return LH_JOIN_NONE;
    if(window->ambiguous)return LH_JOIN_AMBIGUOUS;
    if(!window->address)return LH_JOIN_EMPTY;
    if(!resolved || memcmp(resolved,window->ieee,8))return LH_JOIN_UNRESOLVED;
    return LH_JOIN_ONE;
}
static inline void lh_join_observe(lh_join_window_t *window,int64_t now,uint16_t address,const uint8_t ieee[8]){
    if(now>=window->until_us || window->ambiguous)return;
    char text[17];
    if(!address || address>=0xfff8 || !lh_zigbee_inventory_identity(ieee,text) ||
       (window->address && (window->address!=address || memcmp(window->ieee,ieee,8)))){
        window->ambiguous=true;
        return;
    }
    window->address=address;
    memcpy(window->ieee,ieee,8);
}

// Late ZDO callbacks must not satisfy a newer query after timeout.
typedef struct {uintptr_t token;int64_t until_us;} lh_inventory_query_t;
static inline bool lh_inventory_busy(const lh_inventory_query_t *q,int64_t now){
    return now<q->until_us;
}
static inline uintptr_t lh_inventory_begin(lh_inventory_query_t *q,int64_t now){
    if(lh_inventory_busy(q,now) || q->token==UINTPTR_MAX)return 0;
    q->until_us=now+15000000LL;
    return ++q->token;
}
static inline bool lh_inventory_finish(lh_inventory_query_t *q,int64_t now,uintptr_t token){
    if(!token || q->token!=token || !lh_inventory_busy(q,now))return false;
    q->until_us=0;
    return true;
}

// A single-device probe accepts exactly one switchable application endpoint.
// Skip the Green Power proxy endpoint, which does not represent a lamp.
typedef struct {
    uint8_t list[16],count,selected,profile;
} lh_inventory_endpoints_t;
static inline bool lh_inventory_endpoints(lh_inventory_endpoints_t *out,const uint8_t *list,unsigned count){
    if(!out || !list || !count || count>17)return false;
    lh_inventory_endpoints_t item={0};
    bool proxy=false;
    for(unsigned i=0;i<count;i++){
        uint8_t ep=list[i];
        if(ep==242 && !proxy){proxy=true;continue;}
        if(!ep || ep>240 || item.count>=16 || memchr(item.list,ep,item.count))return false;
        item.list[item.count++]=ep;
    }
    if(!item.count)return false;
    *out=item;
    return true;
}
static inline bool lh_inventory_descriptor(lh_inventory_endpoints_t *item,uint8_t ep,
                                          bool power,bool level,bool color){
    if(!ep || !memchr(item->list,ep,item->count))return false;
    if(!power)return true;
    if(item->selected || (color && !level))return false;
    item->selected=ep;
    // Profile numbers follow the managed lane ABI. The probe must still
    // verify the actual attributes, including XY or CT for color devices.
    item->profile=color?4:level?2:3;
    return true;
}
