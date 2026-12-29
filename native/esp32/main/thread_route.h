#pragma once
#include <stdint.h>

// Advisory only. 1 = current RIO, -1 = recently lost with station, 0 = unknown.
int lh_thread_route_hint(const uint8_t address[16]);

// Number of active ULA routes learned from Router Advertisements.
unsigned lh_thread_route_count(void);
