#pragma once
#include "esp_err.h"
esp_err_t lh_zigbee_start(void);
esp_err_t lh_zigbee_resume(void);
void lh_zigbee_register_console(void);

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
bool lh_zigbee_route_begin(uint8_t mask);
bool lh_zigbee_route_alive(uint8_t mask);
typedef struct { uint64_t number,received; uint16_t endpoint; uint8_t kind,count; } lh_route_input_t;
_Static_assert(sizeof(lh_route_input_t)==24, "Route input ABI");
bool lh_zigbee_route_batch(const lh_route_input_t *inputs,size_t count);
void lh_zigbee_route_end(void);
