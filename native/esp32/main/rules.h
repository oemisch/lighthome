#pragma once
#include <stdbool.h>
#include <stdint.h>

// Owned by a single dispatcher task. Callbacks enqueue, never reenter.
// No pointers, network identities or credentials are persisted in the engine.
typedef struct lh_engine lh_engine_t;
typedef struct { uint8_t kind; uint16_t value; uint8_t rgb[3]; } lh_command_t;
enum { LH_POWER = 1, LH_LEVEL, LH_TEMPERATURE, LH_RGB };
typedef void (*lh_emit_t)(uint8_t slot, lh_command_t command, void *context);
uint32_t lh_rules_self_test(void);
lh_engine_t *lh_engine_new(uint64_t max_age_ms);
void lh_engine_free(lh_engine_t *engine);
bool lh_engine_lamp(lh_engine_t *engine, uint8_t slot, bool enabled, bool on_off_only);
bool lh_engine_wheel(lh_engine_t *engine, uint8_t slot,
                     uint16_t dim1, uint16_t power1, uint16_t dim2, uint16_t power2,
                     uint16_t dim3, uint16_t power3);
void lh_engine_disconnect(lh_engine_t *engine, uint8_t slot);
void lh_engine_observe_white(lh_engine_t *engine, uint8_t slot, bool on, uint8_t level,
                             uint16_t mired, uint16_t min, uint16_t max, uint64_t now_ms,
                             lh_emit_t emit, void *context);
void lh_engine_observe_sunset(lh_engine_t *engine, uint8_t slot, bool on, uint8_t level,
                              uint16_t mired, uint16_t min, uint16_t max, uint64_t now_ms,
                              lh_emit_t emit, void *context);
void lh_engine_event(lh_engine_t *engine, uint8_t source, uint16_t endpoint, uint8_t kind,
                     uint64_t number, uint8_t count, uint64_t now_ms, lh_emit_t emit, void *context);
void lh_engine_event_at(lh_engine_t *engine, uint8_t source, uint16_t endpoint, uint8_t kind,
                        uint64_t number, uint8_t count, uint64_t received_ms, uint64_t dispatch_ms,
                        lh_emit_t emit, void *context);
void lh_engine_wheel_reset(lh_engine_t *engine, uint8_t source);
