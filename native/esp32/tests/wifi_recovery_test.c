#include <assert.h>
#include <stdio.h>

#include "wifi_recovery_policy.h"

static uint64_t exhaust_attempts(lh_wifi_recovery_t *state, uint64_t now)
{
    const unsigned delay[] = {2000, 5000, 10000};
    for (unsigned i = 0; i < sizeof(delay) / sizeof(*delay); ++i) {
        assert(lh_wifi_recovery_next(state, now, false, false) == LH_WIFI_CONNECT);
        lh_wifi_recovery_connect_result(state, now, true);
        assert(lh_wifi_recovery_next(state, now + 100, false, false) == LH_WIFI_WAIT);
        assert(lh_wifi_recovery_next(state, now + 200, false, true) == LH_WIFI_WAIT);
        now += 200 + delay[i];
        assert(lh_wifi_recovery_next(state, now - 1, false, false) == LH_WIFI_WAIT);
    }
    return now;
}

static void check_link_local_recovery(void)
{
    lh_ip6_recovery_t ip = {0};
    assert(lh_ip6_next(&ip, 0, false, false) == LH_IP6_WAIT);
    for (unsigned i = 0; i < 6; ++i) {
        uint64_t now = i * 5000;
        assert(lh_ip6_next(&ip, now, true, false) == LH_IP6_CREATE);
        assert(ip.attempts == i + 1);
        assert(lh_ip6_next(&ip, now + 4999, true, false) == LH_IP6_WAIT);
    }
    // Address arrival at the deadline cancels the entire stale episode.
    assert(lh_ip6_next(&ip, 30000, true, true) == LH_IP6_WAIT);
    assert(lh_ip6_next(&ip, 30001, true, false) == LH_IP6_CREATE);
    assert(ip.attempts == 1 && ip.missing_since_ms == 30001);
    assert(lh_ip6_next(&ip, 60001, true, false) == LH_IP6_REASSOCIATE);
    // A failed disconnect still permits IPv6 requests during cooldown.
    assert(lh_ip6_next(&ip, 60002, true, false) == LH_IP6_CREATE);
    assert(lh_ip6_next(&ip, 60003, true, false) == LH_IP6_WAIT);
    assert(lh_ip6_next(&ip, 60004, false, false) == LH_IP6_WAIT);
    assert(lh_ip6_next(&ip, 62004, true, false) == LH_IP6_CREATE);
    assert(ip.attempts == 1 && ip.missing_since_ms == 62004);
    assert(lh_ip6_next(&ip, 92004, true, false) == LH_IP6_CREATE);
    assert(lh_ip6_next(&ip, 180000, true, false) == LH_IP6_CREATE);
    assert(lh_ip6_next(&ip, 180001, true, false) == LH_IP6_REASSOCIATE);
    assert(lh_ip6_next(&ip, 180002, true, true) == LH_IP6_WAIT);
    assert(lh_ip6_next(&ip, 500000, true, true) == LH_IP6_WAIT);
    // A long gap offline never counts as time missing a link-local address.
    assert(lh_ip6_next(&ip, 500001, true, false) == LH_IP6_CREATE);
    assert(lh_ip6_next(&ip, 500002, false, false) == LH_IP6_WAIT);
    assert(lh_ip6_next(&ip, UINT64_C(5000000000), true, false) == LH_IP6_CREATE);
    assert(lh_ip6_next(&ip, UINT64_C(5000030000), true, false) == LH_IP6_REASSOCIATE);
}

int main(void)
{
    assert(lh_matter_retry_seconds(16,false,0)==1);
    assert(lh_matter_retry_seconds(16,true,20000)==1);
    assert(lh_matter_retry_seconds(16,true,30)==30);
    assert(lh_matter_retry_seconds(1,true,0)==2);
    lh_router_refresh_t routes={0};
    unsigned hits=0;
    for (unsigned ms=0; ms<200000; ms+=250) {
        bool due=lh_router_due(&routes,ms,true);
        assert(due==(ms==4000 || ms==14000 || ms==24000 || ms==34000 || ms==44000));
        hits+=due;
    }
    assert(hits==5 && routes.routine==2 && routes.extra==3);
    routes=(lh_router_refresh_t){0};
    for (unsigned ms=0; ms<80000; ms+=250)
        assert(lh_router_due(&routes,ms,false)==(ms==4000 || ms==40000));
    check_link_local_recovery();
    assert(lh_wifi_reconnect_hint(0,0,0)==0);
    assert(lh_wifi_reconnect_hint(11,0,0)==11);
    assert(lh_wifi_reconnect_hint(40,0,0)==40);
    assert(lh_wifi_reconnect_hint(40,0,1)==0);
    assert(lh_wifi_reconnect_hint(40,2,0)==0);
    assert(lh_wifi_reconnect_hint(11,1,0)==0);
    assert(lh_wifi_reconnect_hint(40,1,0)==40);
    assert(lh_wifi_next_band(0,0)==2);
    assert(lh_wifi_next_band(0,1)==0);
    assert(lh_wifi_next_band(0,2)==1);
    for (unsigned current=0;current<=2;++current) {
        assert(lh_wifi_next_band(1,current)==1);
        assert(lh_wifi_next_band(2,current)==2);
    }
    lh_wifi_recovery_t stalled = {0};
    lh_wifi_recovery_connect_result(&stalled,0,true);
    assert(lh_wifi_recovery_next(&stalled,18000,false,false)==LH_WIFI_CANCEL_CONNECT);
    lh_wifi_scan_stalled(&stalled,0,40,true);
    lh_wifi_scan_stalled(&stalled,1,0,true);
    lh_wifi_scan_stalled(&stalled,2,0,true);
    lh_wifi_scan_stalled(&stalled,0,0,false);
    assert(!stalled.rotate_due);
    lh_wifi_scan_stalled(&stalled,0,0,true);
    assert(lh_wifi_recovery_next(&stalled,19999,false,false)==LH_WIFI_WAIT);
    assert(lh_wifi_recovery_next(&stalled,20000,false,false)==LH_WIFI_STOP_DRIVER);
    lh_wifi_recovery_stop_result(&stalled,20000,true);
    assert(!stalled.rotate_due);
    lh_wifi_recovery_start_result(&stalled,20500,true);
    lh_wifi_scan_stalled(&stalled,0,0,true);
    assert(lh_wifi_recovery_next(&stalled,21000,false,false)==LH_WIFI_CONNECT);
    assert(lh_wifi_recovery_next(&stalled,21500,true,false)==LH_WIFI_WAIT && !stalled.rotate_due);
    lh_wifi_recovery_t state = {0};
    assert(lh_wifi_recovery_next(&state, 0, true, false) == LH_WIFI_WAIT);
    assert(lh_wifi_recovery_next(&state, 8000, true, true) == LH_WIFI_WAIT);
    assert(state.phase == LH_WIFI_ONLINE && state.failures == 0);
    assert(lh_wifi_recovery_next(&state, 9000, false, true) == LH_WIFI_WAIT);
    uint64_t now = exhaust_attempts(&state, 11000);
    assert(lh_wifi_recovery_next(&state, now, false, false) == LH_WIFI_STOP_DRIVER);
    lh_wifi_recovery_stop_result(&state, now, true);
    uint64_t cooldown = state.next_restart_ms;
    assert(lh_wifi_recovery_next(&state, now + 499, false, false) == LH_WIFI_WAIT);
    assert(lh_wifi_recovery_next(&state, now + 500, false, false) == LH_WIFI_START_DRIVER);
    lh_wifi_recovery_start_result(&state, now + 500, false);
    assert(lh_wifi_recovery_next(&state, now + 10499, false, false) == LH_WIFI_WAIT);
    now += 10500;
    assert(lh_wifi_recovery_next(&state, now, false, false) == LH_WIFI_START_DRIVER);
    lh_wifi_recovery_start_result(&state, now, true);
    now = exhaust_attempts(&state, now);
    assert(now < cooldown);
    assert(lh_wifi_recovery_next(&state, now, false, false) == LH_WIFI_CONNECT);
    lh_wifi_recovery_connect_result(&state, now, true);
    uint64_t timeout = now + LH_WIFI_CONNECT_TIMEOUT_MS;
    assert(lh_wifi_recovery_next(&state, timeout, false, false) == LH_WIFI_CANCEL_CONNECT);
    uint64_t retry_at = timeout + 10000;
    assert(retry_at < cooldown);
    assert(lh_wifi_recovery_next(&state, retry_at, false, false) == LH_WIFI_CONNECT);
    lh_wifi_recovery_connect_result(&state, retry_at, false);
    uint64_t restart_at = retry_at + 10000;
    assert(lh_wifi_recovery_next(&state, restart_at - 1, false, false) == LH_WIFI_WAIT);
    assert(lh_wifi_recovery_next(&state, restart_at, false, false) == LH_WIFI_STOP_DRIVER);
    lh_wifi_recovery_stop_result(&state, restart_at, false);
    assert(lh_wifi_recovery_next(&state, restart_at + 9999, false, false) == LH_WIFI_WAIT);
    assert(lh_wifi_recovery_next(&state, restart_at + 10000, false, false) == LH_WIFI_CONNECT);
    lh_wifi_recovery_connect_result(&state, restart_at + 10000, false);
    assert(state.failures == 3 && state.phase == LH_WIFI_WAITING);
    assert(lh_wifi_recovery_next(&state, restart_at + 12000, true, true) == LH_WIFI_WAIT);
    assert(state.phase == LH_WIFI_ONLINE && state.failures == 0);
    puts("Wi-Fi recovery: healthy association, paced retry, stalled attempt, restart and cooldown passed");
}
