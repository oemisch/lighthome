// Simulator adapters only. Firmware owns validation and command parsing.
#ifdef ESP_PLATFORM
#error "Synthetic power fixture cannot run on a board"
#endif
#include "../main/power_route.h"
#include <string.h>

static const lh_power_device_t desk={
    .aid=2, .slot=0, .endpoint=1, .profile=4, .name="desk",
    .ieee={0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88}
};

bool lh_admin_pending(void) { return false; }
bool lh_admin_live_revision(uint64_t revision) { return revision==8; }
bool lh_admin_live_slot(uint64_t revision,unsigned slot) { return revision==8 && slot==desk.slot; }
int32_t lh_hap_devices(uint64_t revision,lh_power_device_t *out,size_t cap)
{
    if (!cap || revision!=8) return -1;
    *out=desk;
    return 1;
}

uint8_t lh_hap_write(const lh_power_device_t *device,int16_t on,int16_t percent)
{
    return !memcmp(device,&desk,sizeof desk) && (on==0 || on==1) && percent==-1;
}

// Supervisor moves this opaque record into the encrypted worker snapshot.
static unsigned char record[128];
static size_t used;
int lh_power_grant_load(uint8_t *out,size_t cap)
{
    if (used>cap) return -1;
    memcpy(out,record,used);
    return (int)used;
}
bool lh_power_grant_save(const uint8_t *in,size_t len)
{
    if (!len || len>sizeof record) return false;
    memcpy(record,in,len);
    used=len;
    return true;
}
bool lh_power_grant_revoke(void) { used=0; return true; }
