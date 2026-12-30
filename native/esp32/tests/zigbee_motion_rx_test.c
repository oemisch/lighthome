#include <stdint.h>
#include <stdbool.h>
#include <assert.h>

enum { ESP_ZB_ZCL_CLUSTER_ID_ON_OFF=6, ESP_ZB_AF_HA_PROFILE_ID=260, ESP_ZB_AF_ZLL_PROFILE_ID=49246,
       ESP_ZB_ZCL_CMD_ON_OFF_ON_WITH_TIMED_OFF_ID=66,
       ESP_ZB_APS_ADDR_MODE_16_GROUP_ENDP_NOT_PRESENT=1, ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT=2 };
typedef struct {
    uint16_t src_short_addr,dst_short_addr,cluster_id,profile_id;
    uint8_t status,security_status,src_endpoint,dst_addr_mode,*asdu;
    unsigned asdu_length;
} esp_zb_apsde_data_ind_t;
static bool motion_armed=true,conflict;
static int64_t esp_timer_get_time(void){return 1;}
static uint16_t esp_zb_get_short_address(void){return 0;}
static bool motion_network(uint8_t *wire){return wire[0]==1;}
static bool child_matches(uint16_t addr,uint8_t *source){return addr==9 && source[0]==4 && !conflict;}
static bool same_target(uint16_t addr,uint8_t *target){return addr==8 && target[0]==3;}
typedef struct {
    uint16_t count,group,ontime;
    uint8_t ctrl;
    bool direct,ambiguous;
} motion_result_t;
#include "../main/zigbee_motion_rx.h"

int main(void){
    motion.child=9;
    motion.until=2;
    motion.wire[0]=1;
    motion.wire[24]=1;
    motion.wire[32]=3;
    motion.source[0]=4;
    uint8_t data[]={0x11,1,66,0,88,2,0,0};
    esp_zb_apsde_data_ind_t frame={.src_short_addr=8,.src_endpoint=1,.profile_id=260,
        .cluster_id=6,.security_status=0xac,.dst_addr_mode=2,.asdu=data,.asdu_length=8};
    assert(!motion_indication(frame) && motion.control==1 && !motion.received);
    frame.src_short_addr=7;
    assert(!motion_indication(frame) && !motion.received);
    frame.src_short_addr=9;
    conflict=true;
    assert(!motion_indication(frame) && !motion.received);
    conflict=false;
    frame.security_status=0;
    assert(!motion_indication(frame) && motion.hints==1 && !motion.result.count);
    frame.security_status=1;
    assert(!motion_indication(frame) && motion.hints==2 && motion.flagged==1 && !motion.result.count);
    motion.received=motion.onoff=motion.hints=motion.flagged=0;
    frame.security_status=0xab;
    frame.profile_id=0;
    assert(!motion_indication(frame) && motion.received==1 && !motion.onoff);
    frame.profile_id=260;
    frame.asdu_length=7;
    assert(!motion_indication(frame) && motion.onoff==1 && !motion.result.count);
    frame.asdu_length=8;
    assert(!motion_indication(frame) && motion.result.count==1 && motion.result.ontime==600);
    assert(!motion_indication(frame) && motion.result.count==1);
    data[1]++;
    frame.dst_addr_mode=1;
    frame.dst_short_addr=5;
    assert(!motion_indication(frame) && motion.result.count==2 && motion.result.ambiguous && !motion.result.group);
    motion.until=1;
    data[1]++;
    assert(!motion_indication(frame) && motion.result.count==2);
}
