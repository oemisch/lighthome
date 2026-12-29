#pragma once
#include <stdbool.h>

// The vendor stack owns network state. The startup adapter only authorizes
// formation on an explicit first-start command, never authenticated resume.
typedef enum {LH_ZB_RESTORE, LH_ZB_FORM, LH_ZB_REFUSE} lh_zb_boot_action_t;
static inline lh_zb_boot_action_t lh_zb_boot_action(bool resume_only,bool factory_new){
    if(!factory_new)return LH_ZB_RESTORE;
    return resume_only?LH_ZB_REFUSE:LH_ZB_FORM;
}
static inline bool lh_zb_formation_allowed(bool resume_only,bool requested){
    return !resume_only&&requested;
}

// Give the dual-band station its initial scan and one retry. A missing AP
// must not indefinitely block local Zigbee operation.
static inline bool lh_zb_wait_station(bool resume,bool connected,unsigned elapsed_ms){
    return resume && !connected && elapsed_ms<45000u;
}
