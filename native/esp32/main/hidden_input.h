#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A reader returns one byte, no data, or an I/O failure. The clock is
// monotonic; the wait callback yields while the transport has no data.
typedef struct {
    void *context;
    int (*read_byte)(void *,uint8_t *);
    uint64_t (*now_ms)(void *);
    void (*wait)(void *);
} lh_hidden_reader_t;

typedef enum {
    LH_HIDDEN_OK=0, LH_HIDDEN_CANCELLED, LH_HIDDEN_INVALID,
    LH_HIDDEN_TIMEOUT, LH_HIDDEN_IO, LH_HIDDEN_TRAILING, LH_HIDDEN_BUSY
} lh_hidden_result_t;

// No printing, storage or allocation. Wipe the output on every failure.
// A successful line is returned only after a short quiet period with no
// additional non-newline input. Cancelled/invalid input is drained as long
// as data is arriving, up to drain_ms. LH_HIDDEN_BUSY means the caller
// must keep the console in discard mode until quiet, never handing an
// ongoing paste to the ordinary REPL. Later independent input remains the
// user's responsibility, and must never contain a setup code.
lh_hidden_result_t lh_hidden_read(const lh_hidden_reader_t *reader,char *out,size_t capacity,
    uint64_t idle_ms,uint64_t total_ms,uint64_t quiet_ms,uint64_t drain_ms);
// Bounded discard pass: returns OK once quiet, IO on error, BUSY otherwise.
lh_hidden_result_t lh_hidden_discard(const lh_hidden_reader_t *reader,uint64_t quiet_ms,uint64_t drain_ms);
void lh_wipe(void *ptr,size_t len);
