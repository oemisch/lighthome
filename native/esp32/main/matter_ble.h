#ifndef LIGHTHOME_MATTER_BLE_H
#define LIGHTHOME_MATTER_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    LH_MATTER_BLE_FAILED = -1,
    LH_MATTER_BLE_BUSY = -2,
    LH_MATTER_BLE_NO_PEER = -3,
    LH_MATTER_BLE_AMBIGUOUS = -4,
    LH_MATTER_BLE_INVALID = -5
};

/* One exclusive commissioning connection. Zero VID/PID leaves that field unconstrained. */
int32_t lh_matter_ble_start(uint16_t discriminator, bool short_discriminator,
                            uint16_t vendor_id, uint16_t product_id);
/* 0 while negotiating, 1 when ready (with peer address and ATT MTU), negative on failure. */
int32_t lh_matter_ble_poll(uint8_t address[6], uint16_t *mtu);
int32_t lh_matter_ble_can_send(void);
/* Queue one C1 GATT write request. Use can_send before consuming a BTP segment. */
int32_t lh_matter_ble_send(const uint8_t *data, size_t len);
/* Read one C2 indication. Zero means no data; the length is never truncated. */
int32_t lh_matter_ble_receive(uint8_t *data, size_t cap);
void lh_matter_ble_stop(void);

/* Match validated Matter service data using the Rust transport parser. */
bool lh_matter_ble_matches(const uint8_t *payload, size_t len, uint16_t discriminator,
                           bool short_discriminator, uint16_t vendor_id, uint16_t product_id);

#endif
