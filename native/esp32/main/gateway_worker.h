#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

// One managed controller owns the lifecycle. Start queues the connection;
// stop invalidates every ticket immediately, even during a blocking handshake.
void lh_hub_register_console(void);
bool lh_hub_start(void);
void lh_hub_stop(void);
// One outstanding CoAP CON per lamp (slots 0..15). GET and PUT use an
// eight-byte token. Offline or busy returns zero. No datagrams are retried.
uint32_t lh_hub_submit(unsigned slot,const uint8_t *request,size_t len,bool write);
// Zero while pending, negative on failure, otherwise the consumed ACK length.
int lh_hub_poll(unsigned slot,uint32_t ticket,uint8_t *response,size_t capacity);
