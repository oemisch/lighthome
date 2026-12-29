#pragma once
#include "config.h"
#include "matter.h"
#include "admin.h"
#include "wifi.h"
#include "zigbee.h"
#include "esp_timer.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

// Used only by the serialised PSK admin listener. A plan authorizes one
// exact frame on this boot. Never replay a possibly successful radio write.
extern bool lh_binding_valid(const uint8_t *json,size_t len,const uint8_t wire[40],uint8_t observed_mask);
static struct {
    uint8_t wire[40];
    uint64_t revision;
    int64_t until;
} binding_plan;

static bool binding_identity(const uint8_t *bytes,const char *id){
    static const char digits[]="0123456789abcdef";
    for(unsigned i=0;i<8;i++){
        if(id[i*2]!=digits[bytes[i]>>4] || id[i*2+1]!=digits[bytes[i]&15])return false;
    }
    return !id[16];
}

static bool binding_request(uint8_t op,uint64_t rev,const uint8_t wire[40],
                            const char *digest,uint8_t *scratch,char result[320]){
    if(op<25 || op>28 || !rev || lh_admin_pending() || !lh_wifi_ready())return false;
    if(op==27){
        bool match=binding_plan.revision==rev && esp_timer_get_time()<binding_plan.until &&
            !memcmp(wire,binding_plan.wire,40);
        binding_plan.revision=0;
        if(!match)return false;
    }
    if(op==26)binding_plan.revision=0;
    if(!lh_matter_maintenance_begin())return false;
    uint64_t saved=0;
    int len=lh_config_load(scratch,LH_CONFIG_MAX,&saved),n=-1;
    lh_zigbee_probe_t p={0};
    if(len<=0 || saved!=rev || !lh_config_inventory_ready())goto done;
    if(op==28){
        if(!lh_zigbee_inventory_preflight(&p))goto done;
        n=snprintf(result,320,"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"bindingVersion\":1,\"groupBind\":%s}\n",
            rev,LH_ZIGBEE_GROUP_BIND?"true":"false");
        goto done;
    }
    if(!lh_zigbee_source_probe(rev,&p))goto done;
    if(op==25){
        n=snprintf(result,320,"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"coordinator\":\"%s\",\"pan\":\"%s\",\"ieee\":\"%s\",\"endpoint\":%u,\"mask\":%u}\n",
            rev,p.coordinator,p.pan,p.ieee,p.endpoint,p.profile);
        goto done;
    }
    uint16_t group=(wire[34]<<8)|wire[35],cluster=(wire[36]<<8)|wire[37];
    if(!binding_identity(wire,p.coordinator) || !binding_identity(wire+8,p.pan) ||
       !binding_identity(wire+16,p.ieee) || wire[24]!=p.endpoint ||
       (group && cluster!=4 && !LH_ZIGBEE_GROUP_BIND) ||
       !lh_binding_valid(scratch,len,wire,p.profile) || !lh_config_inventory_ready())goto done;
    if(op==26){
        memcpy(binding_plan.wire,wire,40);
        binding_plan.revision=rev;
        binding_plan.until=esp_timer_get_time()+120000000;
    }else{
        uint8_t target[8];
        for(unsigned i=0;i<8;i++)target[i]=wire[32-i];
        if(esp_timer_get_time()>=binding_plan.until ||
           !lh_zigbee_bind_step(rev,&p,target,wire[33],group,cluster,binding_plan.until))goto done;
    }
    n=snprintf(result,320,"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"digest\":\"%s\",\"acknowledged\":%s}\n",
        rev,digest,op==27?"true":"false");
done:
    lh_matter_maintenance_end();
    return n>0 && n<320;
}
