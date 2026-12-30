#pragma once
// Included by zigbee_motion.h under the Zigbee lock. Never consume a frame.
static struct {
    uint8_t wire[34],source[8],tsn;
    uint16_t child,received,onoff,control,hints,flagged;
    int64_t until;
    motion_result_t result;
} motion;
static void motion_group(motion_result_t *r,uint16_t group){
    if(r->group && r->group!=group)r->ambiguous=true;
    r->group=r->ambiguous?0:group;
}

static bool motion_indication(esp_zb_apsde_data_ind_t ind){
    // ESP Zigbee 1.6.8 exposes a single flag in the APS indication,
    // not the ZB_APS_STATUS_* enum. Keep unverified observations separate
    // from actionable evidence. Never infer network security from this flag.
    if(!motion_armed || esp_timer_get_time()>=motion.until || ind.status ||
       !motion_network(motion.wire))return false;
    if(motion.child){
        if(ind.src_short_addr!=motion.child){
            // Positive control from the selected router, never a motion event.
            uint8_t lamp[8];
            for(unsigned i=0;i<8;i++)lamp[i]=motion.wire[32-i];
            if(same_target(ind.src_short_addr,lamp) && motion.control<UINT16_MAX)motion.control++;
            return false;
        }
        if(!child_matches(motion.child,motion.source))return false;
    }else if(!same_target(ind.src_short_addr,motion.source))return false;
    if(motion.received<UINT16_MAX)motion.received++;
    if(ind.security_status==1 && motion.flagged<UINT16_MAX)motion.flagged++;
    if(ind.cluster_id!=ESP_ZB_ZCL_CLUSTER_ID_ON_OFF || ind.src_endpoint!=motion.wire[24] ||
       (ind.profile_id!=ESP_ZB_AF_HA_PROFILE_ID && ind.profile_id!=ESP_ZB_AF_ZLL_PROFILE_ID))return false;
    if(motion.onoff<UINT16_MAX)motion.onoff++;
    if(!ind.asdu || ind.asdu_length!=8 || (ind.asdu[0]&0xef)!=1 ||
       ind.asdu[2]!=ESP_ZB_ZCL_CMD_ON_OFF_ON_WITH_TIMED_OFF_ID)return false;
    // A coordinator at short address zero may also get an unspecified
    // destination mode. Count the shape only, without exposing a destination.
    if(motion.hints<UINT16_MAX)motion.hints++;
    if(ind.security_status!=0xab && ind.security_status!=0xac)return false;
    uint16_t group=0;
    if(ind.dst_addr_mode==ESP_ZB_APS_ADDR_MODE_16_GROUP_ENDP_NOT_PRESENT){
        group=ind.dst_short_addr;
        if(!group || group>0xfff7)return false;
    }else if(ind.dst_addr_mode!=ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT ||
             ind.dst_short_addr!=esp_zb_get_short_address())return false;
    motion_result_t *r=&motion.result;
    if(r->count && r->group!=group)r->ambiguous=true;
    motion_group(r,group);
    if(r->count && motion.tsn==ind.asdu[1])return false;
    motion.tsn=ind.asdu[1];
    if(r->count<UINT16_MAX)r->count++;
    r->ctrl=ind.asdu[3];
    r->ontime=ind.asdu[4]|((uint16_t)ind.asdu[5]<<8);
    return false;
}
