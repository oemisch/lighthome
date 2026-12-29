#pragma once
#include <stddef.h>
#include <stdint.h>

// Single worker owns the session. Open requires Wi-Fi and may block for up to
// 12 seconds. Pass the generated gateway identity and PSK as text, never the
// printed setup code. The caller can wipe both strings when open returns.
typedef struct lh_gateway_dtls lh_gateway_dtls_t;
lh_gateway_dtls_t *lh_gateway_open(const char *ipv4,const char *identity,const char *psk);

// One CoAP datagram per call. A zero read means no record before the timeout
// (0 ms polls once). Negative results require closing the session.
int lh_gateway_write(lh_gateway_dtls_t *client,const uint8_t *data,size_t len);
int lh_gateway_read(lh_gateway_dtls_t *client,uint8_t *data,size_t cap,uint32_t timeout_ms);
void lh_gateway_close(lh_gateway_dtls_t *client);
void lh_gateway_register_console(void);
