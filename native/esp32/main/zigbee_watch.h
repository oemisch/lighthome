#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_zigbee_core.h"
#include "rules.h"

#define LH_ZIGBEE_ENDPOINT 1

// Called with the Zigbee lock held or from the stack task.
void lh_watch_network_ready(bool ready);
bool lh_watch_configure(uint16_t short_address, uint8_t endpoint, const char *profile);
void lh_watch_stop(void);
bool lh_watch_active(void);
bool lh_watch_wheel(uint16_t endpoint);
void lh_watch_status(void);
void lh_watch_read_response(const esp_zb_zcl_cmd_read_attr_resp_message_t *response);

bool lh_watch_configure_at(unsigned position,uint16_t short_address,uint8_t endpoint,const char *profile);
bool lh_watch_route_begin(uint8_t mask);
bool lh_watch_route_alive(uint8_t mask);
void lh_watch_route_end(void);
bool lh_watch_route_event(uint16_t endpoint,uint8_t kind,uint64_t number,uint8_t count,uint64_t received);

typedef struct {
    uint64_t stamp;
    uint16_t mired,min,max;
    uint8_t on,level,valid,busy;
} lh_managed_reading_t;
bool lh_watch_managed_configure(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,uint8_t profile);
bool lh_watch_managed_matches(unsigned slot,const uint8_t ieee[8],uint8_t endpoint);
bool lh_watch_managed_snapshot(unsigned slot,lh_managed_reading_t *out);
// For bridge reads/writes, also require that the observation's short address
// still resolves to this stable device. An address change invalidates it.
bool lh_watch_managed_bridge_snapshot(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                      lh_managed_reading_t *out);
bool lh_watch_managed_send(unsigned slot,uint64_t stamp,lh_command_t command);
void lh_watch_managed_stop(void);

enum { LH_WRITE_UNKNOWN, LH_WRITE_PENDING, LH_WRITE_CONFIRMED, LH_WRITE_FAILED };
// Preserve the original watch API's power status constants.
enum { LH_POWER_UNKNOWN=LH_WRITE_UNKNOWN, LH_POWER_PENDING=LH_WRITE_PENDING,
       LH_POWER_CONFIRMED=LH_WRITE_CONFIRMED, LH_POWER_FAILED=LH_WRITE_FAILED };
// Requires the Zigbee lock. Use the stamp of the last valid, idle managed
// snapshot and the expected binding. A zero ticket means no write was sent.
uint64_t lh_watch_managed_power_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint64_t stamp,bool on);
// Confirmation describes the first complete physical readback for this
// ticket. A newer ticket or a rebind makes the old ticket unknown.
uint8_t lh_watch_managed_power_status(unsigned slot,uint64_t ticket);

bool lh_watch_managed_dimmable(unsigned slot);
uint64_t lh_watch_managed_level_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint64_t stamp,uint8_t level,uint16_t transition_ds,bool with_on_off);
uint8_t lh_watch_managed_level_status(unsigned slot,uint64_t ticket);

bool lh_watch_managed_white(unsigned slot);
uint64_t lh_watch_managed_white_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                     uint64_t stamp,uint16_t mired,uint16_t transition_ds);
uint8_t lh_watch_managed_white_status(unsigned slot,uint64_t ticket);

// Separate C-only snapshot preserves the existing Rust managed-reading ABI.
typedef struct {
    lh_managed_reading_t reading;
    uint16_t x,y;
    uint8_t mode;
} lh_rgb_reading_t;
bool lh_watch_managed_rgb_snapshot(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                   lh_rgb_reading_t *out);
uint64_t lh_watch_managed_rgb_begin(unsigned slot,const uint8_t ieee[8],uint8_t endpoint,
                                   uint64_t stamp,uint8_t mode,uint16_t first,uint16_t second,
                                   uint16_t transition_ds);
uint8_t lh_watch_managed_rgb_status(unsigned slot,uint64_t ticket);

// Exclusive read-only probe; call with the same Zigbee lock as managed lanes.
bool lh_watch_probe_begin(const uint8_t ieee[8],uint8_t endpoint,uint8_t profile);
bool lh_watch_probe_snapshot(lh_managed_reading_t *out);
void lh_watch_probe_end(void);
