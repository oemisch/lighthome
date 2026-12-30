#pragma once
#include <stdint.h>
#include <stdbool.h>

// Caller installs the USB-derived minimum provisionally, excluding all other
// clock consumers. This function never adjusts the clock or its lease.
bool lh_phone_time(uint64_t floor, uint64_t *utc);
