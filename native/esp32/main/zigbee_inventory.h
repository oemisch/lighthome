#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// SDK addresses are LSB first; topology stores human-readable MSB first.
static inline bool lh_zigbee_inventory_identity(const uint8_t ieee[8], char text[17])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t any=0, all=255;
    for (size_t i=0;i<8;i++) {
        uint8_t byte=ieee[7-i];
        any|=byte; all&=byte;
        text[i*2]=hex[byte>>4]; text[i*2+1]=hex[byte&15];
    }
    text[16]=0;
    return any!=0 && all!=255;
}
