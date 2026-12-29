#pragma once
#include <stdbool.h>
#include <stdint.h>

// RAM only. One generation covers one uninterrupted 75-second window.
// A queued event from an earlier window must never acquire a later grant.
#define LH_WHEEL_TRIAL_US INT64_C(75000000)

typedef struct {
    uint64_t revision, node;
    int64_t until;
    uint32_t generation;
    uint8_t position;
} lh_wheel_trial_t;

static inline void lh_trial_cancel(lh_wheel_trial_t *t) {
    t->position=0;
    t->until=0;
}

static inline void lh_trial_bind(lh_wheel_trial_t *t, uint8_t action, uint8_t profile,
                                 uint8_t target_position, uint64_t revision, uint64_t node) {
    lh_trial_cancel(t);
    bool eligible=action==9 && profile==1 && target_position==3 && revision && node &&
                  node<=UINT64_C(0xffffffefffffffff);
    t->revision=eligible?revision:0;
    t->node=eligible?node:0;
}

static inline bool lh_trial_healthy(bool running, bool stopping, bool wifi, bool passive,
                                    unsigned lamps, unsigned wheels) {
    return running && !stopping && wifi && passive && lamps==1 && !wheels;
}

static inline uint32_t lh_trial_remaining(lh_wheel_trial_t *t, int64_t now, bool healthy) {
    if (!healthy || now<0 || now>=t->until || now<t->until-LH_WHEEL_TRIAL_US) {
        lh_trial_cancel(t);
        return 0;
    }
    return (uint32_t)((t->until-now+999)/1000);
}

static inline bool lh_trial_arm(lh_wheel_trial_t *t, int64_t now, bool healthy,
                                uint64_t revision, uint64_t node, uint8_t position) {
    if (lh_trial_remaining(t,now,healthy) || !healthy || now<0 || now>INT64_MAX-LH_WHEEL_TRIAL_US ||
        !revision || !node || revision!=t->revision || node!=t->node || !position || position>3 ||
        t->generation==UINT32_MAX) return false;
    t->until=now+LH_WHEEL_TRIAL_US;
    t->position=position;
    ++t->generation;
    return true;
}

static inline uint32_t lh_trial_check(lh_wheel_trial_t *t, int64_t now, bool healthy,
                                      uint64_t revision, uint64_t node, uint8_t position) {
    return lh_trial_remaining(t,now,healthy) && revision==t->revision && node==t->node &&
           position==t->position ? t->generation : 0;
}
