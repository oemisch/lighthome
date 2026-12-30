#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// The destination is always the local gateway, never a caller-selected peer.
#define LH_MOTION_SINK_EP 2
typedef struct {
    uint8_t identity[34];
    uint64_t revision;
    uint16_t address;
    int64_t until;
} lh_sink_plan_t;

static inline bool lh_sink_prepare(lh_sink_plan_t *plan,const uint8_t *wire,uint64_t revision,
                                   uint16_t address,int64_t now,unsigned count,bool direct,bool sink){
    plan->until=0;
    if(!revision || !address || address>=0xfff8 || count!=1 || !direct || sink)return false;
    memcpy(plan->identity,wire,34);
    plan->revision=revision;
    plan->address=address;
    plan->until=now+12000000LL;
    return true;
}

static inline bool lh_sink_take(lh_sink_plan_t *plan,const uint8_t *wire,uint64_t revision,
                                uint16_t address,int64_t now){
    int64_t until=plan->until;
    plan->until=0;
    return now>=0 && now<until && plan->revision==revision && plan->address==address &&
        !memcmp(plan->identity,wire,34);
}
