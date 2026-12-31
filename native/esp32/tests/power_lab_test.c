// cc -std=c11 -Wall -Wextra -Werror tests/power_lab_test.c main/power_route.c -o /tmp/power-lab
#ifdef ESP_PLATFORM
#error "Host test only"
#endif
#include "../main/power_route.h"
#include "../main/matter.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t peer[32] = {1};
static lh_power_grant_t grant = {.principal={1}, .revision=8, .target="desk", .allow_power=true};
static lh_power_route_t routes[] = {
    {.enabled=true, .device={.aid=2,.slot=0,.endpoint=1,.profile=4,.ieee={1},.name="desk"}},
    {.enabled=true, .device={.aid=3,.slot=1,.endpoint=1,.profile=3,.ieee={2},.name="plug"}}
};
static bool live = true;
static int calls;
static uint8_t result = 1;
static int16_t last_on;
static const lh_power_device_t *last_device;

bool lh_admin_live_slot(uint64_t revision, unsigned slot)
{
    return live && revision == 8 && slot < 2;
}

uint8_t lh_hap_write(const lh_power_device_t *d, int16_t on, int16_t percent)
{
    assert(percent == -1 && (on == 0 || on == 1));
    ++calls;
    last_device = d;
    last_on = on;
    return result;
}

static int request(const char *id, const char *revision, int on)
{
    return lh_route_power(peer, &grant, 8, routes, 2, id, revision, on);
}

int main(void)
{
    const uint8_t other[32] = {2};
    assert(!lh_route_power(other, &grant, 8, routes, 2, "desk", "8", 1));
    assert(!lh_route_power(NULL, &grant, 8, routes, 2, "desk", "8", 1));
    assert(!lh_route_power(peer, NULL, 8, routes, 2, "desk", "8", 1));
    grant.allow_power = false;
    assert(!request("desk", "8", 1));
    grant.allow_power = true;
    assert(!request("plug", "8", 1)); // recognized but out of scope
    assert(!request("desk", "7", 1) && !request("desk", "08", 1));
    assert(!request("desk", NULL, 1) && !request(NULL, "8", 1));
    grant.revision = 7;
    assert(!request("desk", "8", 1));
    grant.revision = 8;
    grant.target = "missing";
    assert(!request("missing", "8", 1));
    grant.target = "desk";
    assert(!request("desk", "8", -1) && !request("desk", "8", 2));
    routes[0].enabled = false;
    assert(!request("desk", "8", 1));
    routes[0].enabled = true;
    routes[0].device.profile = 5;
    assert(!request("desk", "8", 1));
    routes[0].device.profile = 4;
    strcpy(routes[1].device.name, "desk");
    assert(!request("desk", "8", 1));
    strcpy(routes[1].device.name, "plug");
    live = false;
    assert(!request("desk", "8", 1));
    live = true;
    assert(calls == 0);
    assert(request("desk", "8", 1) && calls == 1 && last_device == &routes[0].device && last_on == 1);
    grant.target = "plug";
    assert(request("plug", "8", 0) && calls == 2 && last_device == &routes[1].device && last_on == 0);
    result = 2; // wheel priority: do not retry
    assert(!request("plug", "8", 1) && calls == 3);
    result = 0;
    assert(!request("plug", "8", 1) && calls == 4);
    puts("Scoped power host checks passed");
}
