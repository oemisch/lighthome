#pragma once
#include "esp_err.h"
esp_err_t lh_zigbee_start(void);
esp_err_t lh_zigbee_resume(void);
void lh_zigbee_register_console(void);

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
bool lh_zigbee_started(void);
bool lh_zigbee_confirm_closed(void);
typedef struct {
    bool started,ready;
    unsigned channel,failure,remaining_ms,result;
} lh_zigbee_status_t;
typedef struct {
    char coordinator[17],pan[17],ieee[17];
    uint8_t endpoint,profile;
} lh_zigbee_probe_t;
// Pinned ESP Zigbee SDK 1.6.8 documents only IEEE destinations for Bind_req.
// Adding a lamp to a fixed sender group is a separate ZCL operation.
#define LH_ZIGBEE_GROUP_BIND 0
// Source profile bits are On/Off, Level and Color output clusters respectively.
bool lh_zigbee_source_probe(uint64_t revision,lh_zigbee_probe_t *result);
bool lh_zigbee_bind_step(uint64_t revision,const lh_zigbee_probe_t *source,
                         const uint8_t target[8],uint8_t endpoint,uint16_t group,uint16_t cluster,int64_t plan_until_us);
// Op 30 is read-only. Ops 34/35 plan and add a local receiver for a verified child.
bool lh_zigbee_motion_check(uint8_t op,uint64_t revision,const uint8_t wire[35],char out[200]);
bool lh_zigbee_inventory_preflight(lh_zigbee_probe_t *result);
bool lh_zigbee_admin_probe(uint64_t revision,lh_zigbee_probe_t *result);
bool lh_zigbee_admin(uint8_t op,uint64_t revision,lh_zigbee_status_t *out);
bool lh_zigbee_route_begin(uint8_t mask);
bool lh_zigbee_route_alive(uint8_t mask);
typedef struct { uint64_t number,received; uint16_t endpoint; uint8_t kind,count; } lh_route_input_t;
_Static_assert(sizeof(lh_route_input_t)==24, "Route input ABI");
bool lh_zigbee_route_batch(const lh_route_input_t *inputs,size_t count);
void lh_zigbee_route_end(void);

enum {
    LH_ZIGBEE_BRIDGE_UNAVAILABLE = 0,
    LH_ZIGBEE_BRIDGE_OK = 1,
    LH_ZIGBEE_BRIDGE_RETRY = 2,
    LH_ZIGBEE_BRIDGE_WRITE_REJECTED = 3,
    LH_ZIGBEE_BRIDGE_IGNORED_OFF = 5,
};
enum {
    LH_ZIGBEE_BRIDGE_SET_OFF = 0,
    LH_ZIGBEE_BRIDGE_SET_ON = 1,
    LH_ZIGBEE_BRIDGE_TOGGLE = 2,
};
// Read or queue against a fresh, idle managed lane with the exact binding.
// On success the outputs are written; each begin queues at most one explicit
// On/Off command and returns the exact requested power and its ticket.
// Non-blocking, binding-checked snapshot. on, level, mode, x, y, mired, min, max.
uint8_t lh_zigbee_bridge_observe(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,bool rgb,uint16_t out[8]);
uint8_t lh_zigbee_bridge_power_read(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint8_t *on);
uint8_t lh_zigbee_bridge_power_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint8_t operation,uint64_t *ticket,uint8_t *requested_on);
enum {
    LH_ZIGBEE_BRIDGE_TICKET_UNKNOWN = 0,
    LH_ZIGBEE_BRIDGE_TICKET_PENDING = 1,
    LH_ZIGBEE_BRIDGE_TICKET_CONFIRMED = 2,
    LH_ZIGBEE_BRIDGE_TICKET_FAILED = 3,
    LH_ZIGBEE_BRIDGE_TICKET_LOCK_BUSY = 4,
};
uint8_t lh_zigbee_bridge_power_status(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint64_t ticket);

// Level 1..254 requires confirmation of both On and the exact level.
// with_on_off=0 uses plain MoveToLevel and returns IGNORED_OFF without
// a ticket if already off. with_on_off=1 can turn the lamp on.
uint8_t lh_zigbee_bridge_level_read(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint8_t *level);
uint8_t lh_zigbee_bridge_level_begin(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                     uint8_t level,uint16_t transition_ds,uint8_t with_on_off,uint64_t *ticket);
uint8_t lh_zigbee_bridge_level_status(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint64_t ticket);

// White-only lamps. Read the actual range and power together. Writes require
// an on lamp, a target inside that range and a transition of 0..10 deciseconds.
uint8_t lh_zigbee_bridge_white_read(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                    uint16_t *mired,uint16_t *minimum,uint16_t *maximum,uint8_t *on);
uint8_t lh_zigbee_bridge_white_begin(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                     uint16_t mired,uint16_t transition_ds,uint64_t *ticket);
uint8_t lh_zigbee_bridge_white_status(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint64_t ticket);

// RGB lamps. Mode 1 uses exact X/Y, mode 2 uses mired/0. Inactive temperature
// is zero. XY-only lamps have zero bounds. Reject unsupported hue/saturation.
uint8_t lh_zigbee_bridge_rgb_read(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                  uint16_t *x,uint16_t *y,uint16_t *mired,uint16_t *minimum,
                                  uint16_t *maximum,uint8_t *mode,uint8_t *on);
uint8_t lh_zigbee_bridge_rgb_begin(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,
                                   uint8_t mode,uint16_t first,uint16_t second,
                                   uint16_t transition_ds,uint64_t *ticket);
uint8_t lh_zigbee_bridge_rgb_status(uint32_t slot,const uint8_t *ieee,uint8_t endpoint,uint64_t ticket);
