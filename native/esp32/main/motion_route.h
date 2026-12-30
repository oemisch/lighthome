#pragma once
// Only the automatic managed route calls this transport. It shares the
// existing Zigbee lock and never waits on the radio in the Matter task.
static struct {
    bool active,waiting;
    uint16_t parent;
    int64_t refresh,expires;
} motion_route;

static void motion_route_stop(void){
    if(!motion_route.active)return;
    motion_route.active=false;
    motion_armed=false;
    air_stop();
    router_view.query.until_us=0;
}

static void motion_route_request(int64_t now){
    uintptr_t token=lh_inventory_begin(&router_view.query,now);
    if(!token)return;
    router_view.complete=false;
    motion_route.waiting=true;
    esp_zb_zdo_mgmt_lqi_req_param_t req={.start_index=router_view.index,.dst_addr=motion_route.parent};
    esp_zb_zdo_mgmt_lqi_req(&req,router_page,(void*)token);
}

static bool motion_route_tick(uint8_t lamp[8],uint8_t ep,const uint8_t source[8],uint8_t source_ep){
    int64_t now=esp_timer_get_time();
    if(!atomic_load(&ready) || remote_probe || lh_join_remaining(&join_window,now))return false;
    uint16_t parent=esp_zb_address_short_by_ieee(lamp);
    if(!same_target(parent,lamp))return false;
    if(motion_route.active && (parent!=motion_route.parent || !motion_network(motion.wire) ||
       !motion_armed || memcmp(source,motion.source,8)))motion_route_stop();
    if(!motion_route.active){
        if(lh_inventory_busy(&router_view.query,now))return false;
        uint8_t local[8],pan[8];
        esp_zb_get_long_address(local);
        esp_zb_get_extended_pan_id(pan);
        if(!memcmp(local,source,8))return false;
        air_stop();
        for(unsigned i=0;i<8;i++){
            motion.wire[7-i]=local[i];motion.wire[15-i]=pan[i];
            motion.wire[23-i]=source[i];motion.wire[32-i]=lamp[i];
        }
        motion.wire[24]=source_ep;motion.wire[33]=ep;
        memcpy(motion.source,source,8);
        motion.child=0;
        motion.until=INT64_MAX;
        motion.received=motion.onoff=motion.control=motion.hints=motion.flagged=0;
        motion.result=(motion_result_t){0};
        motion_armed=true;
        motion_route.parent=parent;
        motion_route.active=true;
        motion_route.waiting=false;
        motion_route.refresh=motion_route.expires=0;
    }
    if(motion_route.waiting && !lh_inventory_busy(&router_view.query,now)){
        motion_route.waiting=false;
        motion_route.refresh=now+5000000;
        if(router_view.complete){
            if(router_view.index<router_view.total){
                motion_route_request(now);
            }else if(router_view.relationship==ESP_ZB_NWK_RELATIONSHIP_CHILD &&
                     router_view.child!=parent && child_matches(router_view.child,motion.source)){
                if(motion.child!=router_view.child){
                    air_stop();
                    motion.child=router_view.child;
                    if(!air_start(parent)){motion_route_stop();return false;}
                }
                motion_route.refresh=now+60000000;
                motion_route.expires=now+100000000;
            }else{
                motion_route.expires=0;
                motion.child=0;
                air_stop();
            }
        }
    }
    if(!motion_route.waiting && now>=motion_route.refresh){
        router_view.index=0;
        router_view.relationship=router_view.lqi=router_view.controller_lqi=-1;
        esp_zb_get_extended_pan_id(router_view.pan);
        memcpy(router_view.source,source,8);
        motion_route_request(now);
    }
    if(!motion.child || now>=motion_route.expires || !child_matches(motion.child,motion.source) ||
       !air_read(NULL))return false;
    int64_t event=air_stats.event;
    air_stats.event=0;
    now=esp_timer_get_time();
    return event && now>=event && now-event<=2000000;
}

bool lh_motion_poll(const uint8_t target[8],uint8_t ep,const uint8_t source[8],uint8_t source_ep){
    if(!target || !source || !atomic_load(&ready) || !esp_zb_lock_acquire(0))return false;
    uint8_t lamp[8];
    memcpy(lamp,target,8);
    bool event=motion_route_tick(lamp,ep,source,source_ep);
    esp_zb_lock_release();
    return event;
}
