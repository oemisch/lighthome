#include <assert.h>
#include <stdio.h>
#include "../main/zigbee_start_policy.h"
int main(void){
    assert(lh_zb_boot_action(false,false)==LH_ZB_RESTORE);
    assert(lh_zb_boot_action(true,false)==LH_ZB_RESTORE);
    assert(lh_zb_boot_action(false,true)==LH_ZB_FORM);
    assert(lh_zb_boot_action(true,true)==LH_ZB_REFUSE);
    assert(lh_zb_formation_allowed(false,true));
    assert(!lh_zb_formation_allowed(false,false));
    assert(!lh_zb_formation_allowed(true,false));
    assert(!lh_zb_formation_allowed(true,true));
    puts("Zigbee startup policy: resume never forms; unsolicited formation cannot enable routing");
}
