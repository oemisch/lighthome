// Simulator only. The mTLS fixture verifies the connection and resolves
// the grant before invoking this wrapper. There is no radio or HTTP route.
#ifdef ESP_PLATFORM
#error "Synthetic power fixture cannot run on a board"
#endif
#include "power.c"

static const lab_power_route_t desk = {
    .enabled=true,
    .device={.aid=2, .slot=0, .endpoint=1, .profile=4, .name="desk",
             .ieee={0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88}}
};

bool lh_admin_live_slot(uint64_t revision, unsigned slot)
{
    return revision == 8 && slot == desk.device.slot;
}

uint8_t lh_hap_write(const lab_hap_device_t *device, int16_t on, int16_t percent)
{
    return device == &desk.device && (on == 0 || on == 1) && percent == -1;
}

int lab_power(int granted, const char *target, const char *revision, int on)
{
    const uint8_t peer[32] = {1};
    const lab_power_grant_t grant = {
        .principal={1}, .revision=8, .target="desk", .allow_power=granted==1
    };
    return lh_lab_power(peer, &grant, 8, &desk, 1, target, revision, on);
}
