#pragma once

#include <stdbool.h>
#include <stdint.h>

// Band values follow the station_v1 record, not ESP-IDF enum ordinals.
// Only switch after a paced driver stop. Never override an explicit band.
static inline uint8_t lh_wifi_next_band(uint8_t requested, uint8_t current)
{
    return requested ? requested : (current == 0 ? 2 : current == 2 ? 1 : 0);
}

#define LH_WIFI_CONNECT_TIMEOUT_MS 18000u
#define LH_WIFI_RESTART_COOLDOWN_MS 60000u
#define LH_WIFI_RESTART_SETTLE_MS 500u
#define LH_WIFI_START_RETRY_MS 10000u

#define LH_IP6_REQUEST_INTERVAL_MS 5000u
#define LH_IP6_MISSING_TIMEOUT_MS 30000u
#define LH_IP6_REASSOC_COOLDOWN_MS 120000u

typedef struct {
    uint64_t missing_since_ms, next_request_ms, next_reassoc_ms;
    unsigned attempts;
} lh_ip6_recovery_t;

typedef enum {
    LH_IP6_WAIT,
    LH_IP6_CREATE,
    LH_IP6_REASSOCIATE,
} lh_ip6_action_t;

// Only missing link-local IPv6 can trigger a reassociation. Thread routes
// and global addresses may legitimately be absent on a healthy WLAN.
static inline lh_ip6_action_t lh_ip6_next(lh_ip6_recovery_t *state, uint64_t now,
                                         bool associated, bool link_local)
{
    if (!associated || link_local) {
        state->attempts = 0;
        return LH_IP6_WAIT;
    }
    if (!state->attempts) {
        state->missing_since_ms = now;
    } else {
        if (now - state->missing_since_ms >= LH_IP6_MISSING_TIMEOUT_MS &&
            now >= state->next_reassoc_ms) {
            // Pace failed disconnect requests too. Preserve this deadline
            // through the next association and continue creation retries.
            state->next_reassoc_ms = now + LH_IP6_REASSOC_COOLDOWN_MS;
            return LH_IP6_REASSOCIATE;
        }
        if (now < state->next_request_ms) return LH_IP6_WAIT;
    }
    ++state->attempts;
    state->next_request_ms = now + LH_IP6_REQUEST_INTERVAL_MS;
    return LH_IP6_CREATE;
}

// Prefer the most recent channel once. A missing AP or a failed attempt
// always falls back to ranking the entire mesh on the next scan.
static inline uint8_t lh_wifi_reconnect_hint(uint8_t channel, uint8_t band, unsigned failures)
{
    if (failures) return 0;
    if (channel>=1 && channel<=13 && band!=1) return channel;
    if (channel>=36 && channel<=177 && band!=2) return channel;
    return 0;
}

typedef enum {
    LH_WIFI_WAITING,
    LH_WIFI_CONNECTING,
    LH_WIFI_ONLINE,
    LH_WIFI_DRIVER_STOPPED,
} lh_wifi_phase_t;

typedef enum {
    LH_WIFI_WAIT,
    LH_WIFI_CONNECT,
    LH_WIFI_CANCEL_CONNECT,
    LH_WIFI_STOP_DRIVER,
    LH_WIFI_START_DRIVER,
} lh_wifi_recovery_action_t;

typedef struct {
    uint64_t due_ms, next_restart_ms;
    unsigned failures;
    bool rotate_due;
    lh_wifi_phase_t phase;
} lh_wifi_recovery_t;

static inline void lh_wifi_recovery_failed(lh_wifi_recovery_t *state, uint64_t now)
{
    static const unsigned delay_ms[] = {2000, 5000, 10000};
    if (state->failures < sizeof(delay_ms) / sizeof(*delay_ms)) ++state->failures;
    state->phase = LH_WIFI_WAITING;
    state->due_ms = now + delay_ms[state->failures - 1];
}

static inline lh_wifi_recovery_action_t lh_wifi_recovery_next(lh_wifi_recovery_t *state, uint64_t now,
                                                             bool associated, bool attempt_failed)
{
    if (associated) {
        state->rotate_due = false;
        state->phase = LH_WIFI_ONLINE;
        state->failures = 0;
        return LH_WIFI_WAIT;
    }
    if (state->phase == LH_WIFI_ONLINE) {
        state->phase = LH_WIFI_WAITING;
        state->due_ms = now + 2000;
    }
    if (state->phase == LH_WIFI_CONNECTING) {
        if (attempt_failed) {
            lh_wifi_recovery_failed(state, now);
        } else if (now >= state->due_ms) {
            lh_wifi_recovery_failed(state, now);
            return LH_WIFI_CANCEL_CONNECT;
        }
        return LH_WIFI_WAIT;
    }
    if (now < state->due_ms) return LH_WIFI_WAIT;
    if (state->phase == LH_WIFI_DRIVER_STOPPED) return LH_WIFI_START_DRIVER;
    if ((state->rotate_due || state->failures >= 3) && now >= state->next_restart_ms) return LH_WIFI_STOP_DRIVER;
    return LH_WIFI_CONNECT;
}

static inline void lh_wifi_recovery_connect_result(lh_wifi_recovery_t *state, uint64_t now, bool accepted)
{
    if (!accepted) {
        lh_wifi_recovery_failed(state, now);
        return;
    }
    state->phase = LH_WIFI_CONNECTING;
    state->due_ms = now + LH_WIFI_CONNECT_TIMEOUT_MS;
}

static inline void lh_wifi_recovery_stop_result(lh_wifi_recovery_t *state, uint64_t now, bool stopped)
{
    state->rotate_due = false;
    state->next_restart_ms = now + LH_WIFI_RESTART_COOLDOWN_MS;
    state->phase = stopped ? LH_WIFI_DRIVER_STOPPED : LH_WIFI_WAITING;
    state->due_ms = now + (stopped ? LH_WIFI_RESTART_SETTLE_MS : LH_WIFI_START_RETRY_MS);
}

static inline void lh_wifi_recovery_start_result(lh_wifi_recovery_t *state, uint64_t now, bool started)
{
    state->phase = started ? LH_WIFI_WAITING : LH_WIFI_DRIVER_STOPPED;
    state->due_ms = now + (started ? 0 : LH_WIFI_START_RETRY_MS);
    if (started) state->failures = 0;
}

// A full dual-band scan can stall with an active 802.15.4 coordinator.
// Use the normal retry delay and driver cooldown even on this fast path.
static inline void lh_wifi_scan_stalled(lh_wifi_recovery_t *state, uint8_t band,
                                        uint8_t hint, bool zigbee)
{
    if (!band && !hint && zigbee) state->rotate_due = true;
}

// Wi-Fi startup must not consume the online Matter retry budget. A full
// single-lamp watchdog interval already provides its own pacing.
static inline unsigned lh_matter_retry_seconds(unsigned delay, bool online, uint64_t runtime_ms)
{
    if (!online || runtime_ms>=20000) return 1;
    return delay>=15 ? 30 : delay*2;
}

// Two routine solicitations plus at most three on demand per association.
// A request is consumed only when sent. Keep attempts separated even when
// the Wi-Fi task runs late or multiple Matter lanes time out together.
typedef struct {
    uint64_t first_ms, last_ms;
    unsigned routine, extra;
    bool started, pending;
} lh_router_refresh_t;

static inline bool lh_router_due(lh_router_refresh_t *r, uint64_t now, bool request)
{
    if (!r->started) {r->first_ms=now; r->started=true;}
    r->pending |= request && r->extra<3;
    uint64_t age=now-r->first_ms;
    if ((r->routine || r->extra) && now-r->last_ms<10000) return false;
    if ((!r->routine && age>=4000) || (r->routine==1 && age>=40000)) ++r->routine;
    else if (r->pending && age>=14000) ++r->extra;
    else return false;
    r->last_ms=now;
    r->pending=false;
    return true;
}
