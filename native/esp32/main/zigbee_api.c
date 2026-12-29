#include "admin.h"
#include "config.h"
#include "matter.h"
#include "wifi.h"
#include "zigbee.h"
#include <inttypes.h>
#include <stdio.h>

// One policy for authenticated HTTPS and binary admin requests. Status and
// close stay available during rollback or when a controller is active.
bool lh_zigbee_request(uint8_t op,uint64_t rev,uint8_t *scratch,char result[320]){
    if(!rev || op<19 || op>24)return false;
    bool exclusive=op!=19 && op!=22;
    if(exclusive && (lh_admin_pending() || !lh_wifi_ready() || !lh_matter_maintenance_begin()))
        return false;
    uint64_t saved=0;
    int n=-1;
    lh_zigbee_probe_t p={0};
    lh_zigbee_status_t z={0};
    if(lh_config_load(scratch,LH_CONFIG_MAX,&saved)<=0 || saved!=rev)goto done;
    if(exclusive && !lh_config_inventory_ready())goto done;
    if((op==21 || op==24) && !lh_zigbee_inventory_preflight(&p))goto done;
    if(op==24){
        n=snprintf(result,320,"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"coordinator\":\"%s\",\"pan\":\"%s\",\"previous\":\"%s\"}\n",
            rev,p.coordinator,p.pan,p.ieee);
    }else if(op==23){
        if(!lh_zigbee_admin_probe(rev,&p))goto done;
        n=snprintf(result,320,"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"coordinator\":\"%s\",\"pan\":\"%s\",\"ieee\":\"%s\",\"endpoint\":%u,\"profile\":%u}\n",
            rev,p.coordinator,p.pan,p.ieee,p.endpoint,p.profile);
    }else{
        if(!lh_zigbee_admin(op,rev,&z))goto done;
        n=snprintf(result,320,"{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"started\":%s,\"ready\":%s,\"channel\":%u,\"failure\":%u,\"remaining_ms\":%u,\"result\":%u}\n",
            rev,z.started?"true":"false",z.ready?"true":"false",z.channel,z.failure,z.remaining_ms,z.result);
    }
done:
    if(exclusive)lh_matter_maintenance_end();
    return n>0 && n<320;
}
