#include "power.h"
#include "../main/matter.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

extern uint8_t lh_hap_write(const lab_hap_device_t *device, int16_t on, int16_t percent);

static bool allowed_id(const char *id)
{
    if (!id || id[0] < 'a' || id[0] > 'z') return false;
    for (size_t i = 1; i <= 40; ++i) {
        char c = id[i];
        if (!c) return true;
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '-') return false;
    }
    return false;
}

int lh_lab_power(const uint8_t peer[32], const lab_power_grant_t *grant,
                 uint64_t active_revision, const lab_power_route_t *routes, size_t count,
                 const char *target, const char *revision, int on)
{
    static const uint8_t absent[32] = {0};
    static const uint8_t broadcast[8] = {255,255,255,255,255,255,255,255};
    if (!grant || !grant->allow_power || !peer || !memcmp(peer, absent, sizeof absent) ||
        memcmp(grant->principal, peer, sizeof grant->principal) ||
        !active_revision || grant->revision != active_revision || !revision ||
        !allowed_id(target) || !grant->target || strcmp(target, grant->target) ||
        !routes || !count || count > 16 || (on != 0 && on != 1)) return 0;

    char expected[21];
    int n = snprintf(expected, sizeof expected, "%" PRIu64, active_revision);
    if (n <= 0 || (size_t)n >= sizeof expected || strcmp(revision, expected)) return 0;

    const lab_hap_device_t *match = NULL;
    for (size_t i = 0; i < count; ++i) {
        const lab_hap_device_t *d = &routes[i].device;
        if (strncmp(d->name, target, sizeof d->name)) continue;
        if (match || !routes[i].enabled) return 0;
        match = d;
    }
    // Rust profiles 1..4 are white, dimmable, outlet and RGB. Never route
    // a request through a fallback slot or synthesize a brightness change.
    if (!match || match->profile < 1 || match->profile > 4 || match->slot >= 16 ||
        match->aid < 2 || !match->endpoint || match->endpoint > 240 ||
        !memcmp(match->ieee, absent, sizeof match->ieee) ||
        !memcmp(match->ieee, broadcast, sizeof match->ieee) ||
        !lh_admin_live_slot(active_revision, match->slot)) return 0;
    return lh_hap_write(match, (int16_t)on, -1) == 1;
}
