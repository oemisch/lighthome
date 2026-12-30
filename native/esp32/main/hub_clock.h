#pragma once
#include <stdint.h>
#include <stdbool.h>

// A separate local TLS-PSK time authority. Never use an admin or setup key.
typedef struct {
    uint8_t key[32];
    char ipv4[16];
    uint16_t port;
} lh_clock_source_t;

bool lh_clock_read(const lh_clock_source_t *source, uint64_t floor, uint64_t *utc);
bool lh_clock_current(uint64_t sample, int64_t since_us, uint64_t wall);
