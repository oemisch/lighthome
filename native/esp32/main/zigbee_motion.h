#pragma once
#include "nwk/esp_zigbee_nwk.h"
// Private to zigbee.c. The Zigbee lock serializes the two callbacks with
// admin reads. Neither callback retains an admin buffer or consumes a frame.
typedef struct {
    uint16_t count,group,ontime;
    uint8_t ctrl;
    bool direct,ambiguous;
} motion_result_t;
static struct {
    uint8_t source[8],target[8],src_ep,dst_ep,index,total;
    bool complete_page,sink;
    uint8_t local[8];
    lh_inventory_query_t query;
    motion_result_t result;
} motion_table;

static bool motion_network(const uint8_t *wire){
    uint8_t owner[8],pan[8];
    if(!atomic_load(&ready) || esp_zb_bdb_is_factory_new())return false;
    esp_zb_get_long_address(owner);
    esp_zb_get_extended_pan_id(pan);
    for(unsigned i=0;i<8;i++)
        if(owner[i]!=wire[7-i] || pan[i]!=wire[15-i])return false;
    return true;
}

// Only on explicit observation start. Never log addresses, and never
// equate a missing local neighbor with an unreachable routed device.
static void motion_neighbors(const uint8_t wire[35]){
    esp_zb_nwk_info_iterator_t it=ESP_ZB_NWK_INFO_ITERATOR_INIT;
    esp_zb_nwk_neighbor_info_t entry;
    int sample[2]={-1,-1};
    for(unsigned n=0;n<256;n++){
        esp_err_t err=esp_zb_nwk_get_next_neighbor(&it,&entry);
        if(err==ESP_ERR_NOT_FOUND){
            for(unsigned k=0;k<2;k++)lh_radio_record(LH_ZB_NEIGHBOR,k,sample[k]);
            return;
        }
        if(err!=ESP_OK)return;
        for(unsigned k=0;k<2;k++){
            const uint8_t *peer=wire+(k?25:16);
            unsigned i=0;
            while(i<8 && entry.ieee_addr[i]==peer[7-i])i++;
            if(i!=8)continue;
            // low byte first: LQI, signed RSSI, age, relationship.
            if(entry.relationship>ESP_ZB_NWK_RELATIONSHIP_UNAUTHENTICATED_CHILD)return;
            sample[k]=entry.lqi | ((uint8_t)entry.rssi<<8) |
                (entry.age<<16) | (entry.relationship<<24);
        }
    }
}

// A sleepy sender may not be cached by the coordinator after restart.
// For this read-only operation recheck the full IEEE/short mapping at its
// authenticated parent before and after the request. Reject local conflicts.
static bool child_matches(uint16_t address,uint8_t source[8]){
    uint8_t actual[8];
    if(esp_zb_ieee_address_by_short(address,actual)==ESP_OK &&
       memcmp(actual,source,8))return false;
    uint16_t known=esp_zb_address_short_by_ieee(source);
    return known==0xffff || known==address;
}

#include "zigbee_motion_rx.h"
#include "motion_air.h"

static void motion_page(const esp_zb_zdo_binding_table_info_t *page,void *context){
    if(!lh_inventory_finish(&motion_table.query,esp_timer_get_time(),(uintptr_t)context) ||
       !page || page->status!=ESP_ZB_ZDP_STATUS_SUCCESS || page->index!=motion_table.index ||
       (page->index && page->total!=motion_table.total) ||
       page->index+page->count>page->total || (!page->count && page->total))return;
    const esp_zb_zdo_binding_table_record_t *entry=page->record;
    motion_result_t *r=&motion_table.result;
    for(unsigned i=0;i<page->count;i++){
        if(!entry)return;
        if(!memcmp(entry->src_address,motion_table.source,8) && entry->src_endp==motion_table.src_ep &&
           entry->cluster_id==ESP_ZB_ZCL_CLUSTER_ID_ON_OFF){
            r->count++;
            if(entry->dst_addr_mode==ESP_ZB_ZDO_BIND_DST_ADDR_MODE_16_BIT_GROUP){
                uint16_t group=entry->dst_address.addr_short;
                if(!group || group>0xfff7)return;
                motion_group(r,group);
            }else if(entry->dst_addr_mode==ESP_ZB_ZDO_BIND_DST_ADDR_MODE_64_BIT_EXTENDED){
                if(entry->dst_endp==motion_table.dst_ep && !memcmp(entry->dst_address.addr_long,motion_table.target,8))
                    r->direct=true;
                if(entry->dst_endp==LH_MOTION_SINK_EP && !memcmp(entry->dst_address.addr_long,motion_table.local,8))
                    motion_table.sink=true;
            }else return;
        }
        entry=entry->next;
    }
    if(entry)return;
    motion_table.index+=page->count;
    motion_table.total=page->total;
    motion_table.complete_page=true;
}

// The sender may be a sleepy child of the lamp. Read its router's neighbor
// table without changing bindings or trusting an old short address.
static struct {
    lh_inventory_query_t query;
    uint8_t source[8],pan[8],index,total;
    int relationship,lqi,controller_lqi;
    uint16_t child;
    bool complete;
} router_view;

static void router_page(const esp_zb_zdo_mgmt_lqi_rsp_t *page,void *context){
    if(!lh_inventory_finish(&router_view.query,esp_timer_get_time(),(uintptr_t)context) ||
       !page || page->status!=ESP_ZB_ZDP_STATUS_SUCCESS ||
       page->start_index!=router_view.index ||
       (page->start_index && page->neighbor_table_entries!=router_view.total) ||
       page->start_index+page->neighbor_table_list_count>page->neighbor_table_entries ||
       (!page->neighbor_table_list_count && page->neighbor_table_entries) ||
       (page->neighbor_table_list_count && !page->neighbor_table_list))return;
    uint8_t local[8];
    esp_zb_get_long_address(local);
    for(unsigned i=0;i<page->neighbor_table_list_count;i++){
        const esp_zb_zdo_neighbor_table_list_record_t *e=&page->neighbor_table_list[i];
        if(memcmp(e->extended_pan_id,router_view.pan,8))return;
        if(!memcmp(e->extended_addr,router_view.source,8)){
            if(router_view.relationship!=-1 || e->relationship>5 || !e->network_addr ||
               e->network_addr>=0xfff8)return;
            router_view.child=e->network_addr;
            router_view.relationship=e->relationship;
            router_view.lqi=e->lqi;
        }else if(!memcmp(e->extended_addr,local,8)){
            if(e->network_addr || router_view.controller_lqi!=-1)return;
            router_view.controller_lqi=e->lqi;
        }
    }
    router_view.index+=page->neighbor_table_list_count;
    router_view.total=page->neighbor_table_entries;
    router_view.complete=true;
}

#include "motion_route.h"

static bool router_neighbors(const uint8_t wire[35],bool *locked,char out[200],int64_t deadline){
    if(lh_inventory_busy(&router_view.query,esp_timer_get_time()))return false;
    router_view.index=0;
    router_view.relationship=router_view.lqi=router_view.controller_lqi=-1;
    uint8_t target[8];
    esp_zb_get_extended_pan_id(router_view.pan);
    for(unsigned i=0;i<8;i++){
        target[i]=wire[32-i];
        router_view.source[i]=wire[23-i];
    }
    uint16_t address=esp_zb_address_short_by_ieee(target);

    do{
        if(!same_target(address,target) || esp_timer_get_time()>=deadline)return false;
        uintptr_t token=lh_inventory_begin(&router_view.query,esp_timer_get_time());
        if(!token)return false;
        router_view.query.until_us=deadline;
        router_view.complete=false;
        esp_zb_zdo_mgmt_lqi_req_param_t req={.start_index=router_view.index,.dst_addr=address};
        esp_zb_zdo_mgmt_lqi_req(&req,router_page,(void *)token);
        while(lh_inventory_busy(&router_view.query,esp_timer_get_time())){
            esp_zb_lock_release();
            vTaskDelay(pdMS_TO_TICKS(40));
            *locked=lock_ready();
            if(!*locked)return false;
        }
        if(!router_view.complete || !motion_network(wire) || !same_target(address,target))return false;
    }while(router_view.index<router_view.total);
    if(!out)return router_view.relationship==ESP_ZB_NWK_RELATIONSHIP_CHILD &&
        router_view.child!=address;
    int n=snprintf(out,200,"\"entries\":%u,\"relationship\":%d,\"lqi\":%d,\"controllerLqi\":%d",
        router_view.total,router_view.relationship,router_view.lqi,router_view.controller_lqi);
    return n>0 && n<200;
}


static bool motion_read_table(const uint8_t wire[35],bool *locked){
    // Keep the monotonically increasing callback token even across failed reads.
    motion_table.result=(motion_result_t){0};
    motion_table.index=0;
    motion_table.sink=false;
    esp_zb_get_long_address(motion_table.local);
    motion_table.src_ep=wire[24];
    motion_table.dst_ep=wire[33];
    for(unsigned i=0;i<8;i++){
        motion_table.source[i]=wire[23-i];
        motion_table.target[i]=wire[32-i];
    }
    uint16_t address=esp_zb_address_short_by_ieee(motion_table.source);
    int64_t deadline=esp_timer_get_time()+15000000LL;
    bool via_parent=wire[34]==4;
    if(via_parent){
        if(!router_neighbors(wire,locked,NULL,deadline))return false;
        address=router_view.child;
    }
    do{
        if(esp_timer_get_time()>=deadline || (via_parent ? !child_matches(address,motion_table.source) :
           !same_target(address,motion_table.source)))return false;
        uintptr_t token=lh_inventory_begin(&motion_table.query,esp_timer_get_time());
        if(!token)return false;
        motion_table.query.until_us=deadline;
        motion_table.complete_page=false;
        esp_zb_zdo_mgmt_bind_param_t req={.start_index=motion_table.index,.dst_addr=address};
        esp_zb_zdo_binding_table_req(&req,motion_page,(void *)token);
        while(lh_inventory_busy(&motion_table.query,esp_timer_get_time())){
            esp_zb_lock_release();
            vTaskDelay(pdMS_TO_TICKS(40));
            *locked=lock_ready();
            if(!*locked)return false;
        }
        if(!motion_table.complete_page || !motion_network(wire) ||
           (via_parent ? !child_matches(address,motion_table.source) : !same_target(address,motion_table.source)))return false;
    }while(motion_table.index<motion_table.total);
    if(!via_parent)return true;
    return router_neighbors(wire,locked,NULL,deadline) && router_view.child==address &&
        child_matches(address,motion_table.source);
}

static lh_sink_plan_t sink_plan;
static lh_inventory_query_t sink_query;
static bool sink_ack;

static void sink_response(esp_zb_zdp_status_t status,void *context){
    if(lh_inventory_finish(&sink_query,esp_timer_get_time(),(uintptr_t)context))
        sink_ack=status==ESP_ZB_ZDP_STATUS_SUCCESS;
}

static bool sink_apply(const uint8_t wire[35],uint64_t revision,bool *locked){
    int64_t deadline=sink_plan.until;
    if(esp_timer_get_time()>=deadline || !router_neighbors(wire,locked,NULL,deadline) ||
       !lh_sink_take(&sink_plan,wire,revision,router_view.child,esp_timer_get_time()) ||
       !child_matches(router_view.child,router_view.source) || remote_probe ||
       lh_join_remaining(&join_window,esp_timer_get_time()) || !motion_network(wire))return false;
    esp_zb_zdo_bind_req_param_t req={.req_dst_addr=router_view.child,.src_endp=wire[24],
        .cluster_id=ESP_ZB_ZCL_CLUSTER_ID_ON_OFF,
        .dst_addr_mode=ESP_ZB_ZDO_BIND_DST_ADDR_MODE_64_BIT_EXTENDED,.dst_endp=LH_MOTION_SINK_EP};
    memcpy(req.src_address,router_view.source,8);
    esp_zb_get_long_address(req.dst_address_u.addr_long);
    uintptr_t token=lh_inventory_begin(&sink_query,esp_timer_get_time());
    if(!token || esp_timer_get_time()>=deadline)return false;
    sink_ack=false;
    esp_zb_zdo_device_bind_req(&req,sink_response,(void *)token);
    while(lh_inventory_busy(&sink_query,esp_timer_get_time())){
        esp_zb_lock_release();
        vTaskDelay(pdMS_TO_TICKS(40));
        *locked=lock_ready();
        if(!*locked)return false;
    }
    return sink_ack && sink_query.token==token && motion_network(wire);
}

bool lh_zigbee_motion_check(uint8_t op,uint64_t revision,const uint8_t wire[35],char out[200]){
    if(!wire || !out || wire[34]>9 || !wire[24] || wire[24]>240 || !wire[33] || wire[33]>240 ||
       !memcmp(wire+16,wire+25,8) || !memcmp(wire,wire+16,8) || !memcmp(wire,wire+25,8) ||
       !lock_ready())return false;
    bool locked=true,ok=false;
    const motion_result_t *r=&motion.result;
    if(!motion_network(wire) || remote_probe || lh_join_remaining(&join_window,esp_timer_get_time()))goto done;
    if(motion_route.active){
        if(op!=30 || !motion_armed || !motion.child || memcmp(motion.wire,wire,34) ||
           esp_timer_get_time()>=motion_route.expires)goto done;
        if(wire[34]==8)ok=air_read(out);
        if(wire[34]==9)ok=air_header(out);
        goto done;
    }
    if(op!=30 && (wire[34]!=4 || (op!=34 && op!=35)))goto done;
    if(op==35){
        if(!sink_apply(wire,revision,&locked))goto done;
        strcpy(out,"\"acknowledged\":true");
        ok=true;
        goto done;
    }
    if(op==34)sink_plan.until=0;
    if(wire[34]==3){
        ok=router_neighbors(wire,&locked,out,esp_timer_get_time()+15000000LL);
        goto done;
    }
    if(wire[34]==2 || wire[34]==4){
        if(lh_inventory_busy(&motion_table.query,esp_timer_get_time()) || !motion_read_table(wire,&locked))goto done;
        r=&motion_table.result;
        if(op==34 && !lh_sink_prepare(&sink_plan,wire,revision,router_view.child,esp_timer_get_time(),
            r->count,r->direct,motion_table.sink))goto done;
    }else if(wire[34]==1 || wire[34]==5 || wire[34]==7){
        uint16_t child=0;
        if(wire[34]==5 || wire[34]==7){
            uint8_t source[8];
            for(unsigned i=0;i<8;i++)source[i]=wire[23-i];
            if(!router_neighbors(wire,&locked,NULL,esp_timer_get_time()+15000000LL) ||
               !child_matches(router_view.child,source))goto done;
            child=router_view.child;
        }
        air_stop();
        motion.child=child;
        motion.received=motion.onoff=motion.control=motion.hints=motion.flagged=0;
        motion_neighbors(wire);
        memcpy(motion.wire,wire,34);
        for(unsigned i=0;i<8;i++)motion.source[i]=wire[23-i];
        motion.result=(motion_result_t){0};
        motion.until=esp_timer_get_time()+600000000LL;
        motion_armed=true;
        if(wire[34]==7){
            uint8_t lamp[8];
            for(unsigned i=0;i<8;i++)lamp[i]=wire[32-i];
            ok=air_start(esp_zb_address_short_by_ieee(lamp)) && air_read(out);
            if(!ok){air_stop();motion_armed=false;}
            goto done;
        }
    }else if(!motion_armed || memcmp(motion.wire,wire,34))goto done;
    if(wire[34]==6 || wire[34]>=8){
        if(!motion.child || esp_timer_get_time()>=motion.until ||
           !router_neighbors(wire,&locked,NULL,esp_timer_get_time()+15000000LL) ||
           !motion_armed || motion.child!=router_view.child || !child_matches(motion.child,motion.source) ||
           esp_timer_get_time()>=motion.until)goto done;
    }else if(!wire[34] && motion.child)goto done;
    if(wire[34]==9){ok=air_header(out);goto done;}
    if(wire[34]==8){ok=air_read(out);goto done;}
    int n=snprintf(out,200,"\"count\":%u,\"group\":%u,\"direct\":%s,\"ctrl\":%u,\"ontime\":%u,\"ambiguous\":%s",
        r->count,r->group,r->direct?"true":"false",r->ctrl,r->ontime,r->ambiguous?"true":"false");
    if(n>0 && n<200 && wire[34]==4){
        int extra=snprintf(out+n,200-n,",\"sink\":%s",motion_table.sink?"true":"false");
        if(extra<=0 || extra>=200-n)goto done;
        n+=extra;
    }
    if(n>0 && n<200 && wire[34]>=5){
        int extra=snprintf(out+n,200-n,",\"received\":%u,\"onoff\":%u,\"control\":%u,\"hints\":%u,\"flagged\":%u",
            motion.received,motion.onoff,motion.control,motion.hints,motion.flagged);
        if(extra<=0 || extra>=200-n)goto done;
    }
    ok=n>0 && n<200;
done:
    if(locked)esp_zb_lock_release();
    return ok;
}
