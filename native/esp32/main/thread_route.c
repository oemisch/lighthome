#include "thread_route.h"

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "esp_timer.h"
#include "lwip/inet_chksum.h"
#include "lwip/nd6.h"
#include "lwip/timeouts.h"
#include "lwip_default_hooks.h"
#include "lwip/prot/icmp6.h"
#include "lwip/prot/ip6.h"
#include "lwip/prot/nd6.h"

// RFC 4191 subset for Thread off-mesh-routable prefixes. lwIP still owns
// Router Advertisement processing, on-link prefixes and default routing.
#define MAX_ROUTES 8
#define PREFIX_BYTES 8
#define RA_HEADER_BYTES 16
#define RA_HOP_LIMIT 255
#define ROUTE_OPTION_BYTES 16
#define RIO_EXPIRY_CHECK_MS 1000

typedef struct {
    struct netif *station;
    ip6_addr_t router;
    uint8_t prefix[PREFIX_BYTES];
    int64_t expires_us;
    int8_t preference;
} thread_route_t;

// All route slots and the ND6 destination cache are accessed on the lwIP
// TCP/IP core. Other tasks can only see the count and prefix hints.
static thread_route_t routes[MAX_ROUTES];
static atomic_uint route_count;
// Do not expose netif pointers outside lwIP. Remember the last station's
// prefixes briefly so a reconnect can avoid sending CASE into a stale route.
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
static portMUX_TYPE hint_lock=portMUX_INITIALIZER_UNLOCKED;
#define HINT_ENTER() portENTER_CRITICAL(&hint_lock)
#define HINT_EXIT() portEXIT_CRITICAL(&hint_lock)
#else
// The host route harness runs synchronously.
#define HINT_ENTER() ((void)0)
#define HINT_EXIT() ((void)0)
#endif
typedef struct {
    uint8_t prefix[PREFIX_BYTES];
    int64_t until_us;
} route_hint_t;
static route_hint_t current[MAX_ROUTES], lost[MAX_ROUTES];

int lh_thread_route_hint(const uint8_t address[16])
{
    if (!address || (address[0] & 0xfe) != 0xfc) return 0;
    int64_t now = esp_timer_get_time();
    int result = 0;
    HINT_ENTER();
    for (unsigned i = 0; i < MAX_ROUTES; ++i) {
        if (current[i].until_us > now && !memcmp(address,current[i].prefix,PREFIX_BYTES)) {
            result = 1;
            break;
        }
        if (lost[i].until_us > now && !memcmp(address,lost[i].prefix,PREFIX_BYTES))
            result = -1;
    }
    HINT_EXIT();
    return result;
}

static void publish_hints(void)
{
    HINT_ENTER();
    for (unsigned i = 0; i < MAX_ROUTES; ++i) {
        memcpy(current[i].prefix, routes[i].prefix, PREFIX_BYTES);
        current[i].until_us = routes[i].station ? routes[i].expires_us : 0;
    }
    HINT_EXIT();
}
static bool watching_netif;
static bool expiry_scheduled;
static netif_ext_callback_t station_callback;

unsigned lh_thread_route_count(void)
{
    return atomic_load(&route_count);
}

static void routing_changed(void)
{
    unsigned active = 0;
    for (unsigned i = 0; i < MAX_ROUTES; i++) {
        active += routes[i].station != NULL;
    }
    publish_hints();
    atomic_store(&route_count, active);
    // Cached destinations can still point at an earlier default or RIO router.
    nd6_clear_destination_cache();
}

static void expire_routes(void *unused)
{
    (void)unused;
    bool changed = false;
    bool finite = false;
    int64_t now = esp_timer_get_time();
    expiry_scheduled = false;
    for (unsigned i = 0; i < MAX_ROUTES; i++) {
        thread_route_t *route = &routes[i];
        if (!route->station || route->expires_us == INT64_MAX) continue;
        if (route->expires_us <= now) {
            route->station = NULL;
            changed = true;
        } else {
            finite = true;
        }
    }
    if (changed) routing_changed();
    if (finite) {
        expiry_scheduled = true;
        sys_timeout(RIO_EXPIRY_CHECK_MS, expire_routes, NULL);
    }
}

static void station_changed(struct netif *netif, netif_nsc_reason_t reason,
                            const netif_ext_callback_args_t *args)
{
    bool down = (reason & LWIP_NSC_NETIF_REMOVED)
        || ((reason & LWIP_NSC_LINK_CHANGED) && args->link_changed.state == 0)
        || ((reason & LWIP_NSC_STATUS_CHANGED) && args->status_changed.state == 0);
    if (!down) return;
    bool changed = false;
    int64_t now = esp_timer_get_time();
    HINT_ENTER();
    for (unsigned i = 0; i < MAX_ROUTES; i++) {
        if (routes[i].station == netif) {
            if (!changed) memset(lost, 0, sizeof(lost));
            if (routes[i].expires_us > now) {
                memcpy(lost[i].prefix, routes[i].prefix, PREFIX_BYTES);
                lost[i].until_us = now + 30000000LL;
            }
            current[i].until_us = 0;
            routes[i].station = NULL;
            changed = true;
        }
    }
    HINT_EXIT();
    if (changed) routing_changed();
}

static bool update_route(struct netif *station, const ip6_addr_t *router,
                         const uint8_t option[ROUTE_OPTION_BYTES])
{
    // /64 with two or three 8-byte units (RFC 4191 §2.3). The trailing
    // prefix bits in the longer encoding are reserved and ignored.
    if (option[2] != 64 || (option[8] & 0xfe) != 0xfc) return false;
    unsigned encoded_preference = (option[3] >> 3) & 3u;
    if (encoded_preference == 2) return false;
    int8_t preference = encoded_preference == 3 ? -1 : (int8_t)encoded_preference;
    uint32_t lifetime = ((uint32_t)option[4] << 24) | ((uint32_t)option[5] << 16)
                      | ((uint32_t)option[6] << 8) | option[7];
    thread_route_t *matching = NULL, *empty = NULL;
    for (unsigned i = 0; i < MAX_ROUTES; i++) {
        thread_route_t *route = &routes[i];
        if (route->station == station && ip6_addr_eq(&route->router, router)
            && memcmp(route->prefix, option + 8, PREFIX_BYTES) == 0) {
            matching = route;
            break;
        }
        if (!route->station && !empty) empty = route;
    }
    if (!lifetime) {
        if (!matching) return false;
        matching->station = NULL;
        return true;
    }
    thread_route_t *route = matching ? matching : empty;
    if (!route) return false;
    bool changed = !matching || route->preference != preference;
    route->station = station;
    ip6_addr_copy(route->router, *router);
    memcpy(route->prefix, option + 8, PREFIX_BYTES);
    route->preference = preference;
    route->expires_us = lifetime == UINT32_MAX ? INT64_MAX
                                            : esp_timer_get_time() + (int64_t)lifetime * 1000000;
    if (lifetime != UINT32_MAX && !expiry_scheduled) {
        expiry_scheduled = true;
        sys_timeout(RIO_EXPIRY_CHECK_MS, expire_routes, NULL);
    }
    if (!changed) publish_hints(); // lifetime refresh without a cache flush
    return changed;
}

static void read_router_advertisement(struct pbuf *p, struct netif *station)
{
    if (p->len < IP6_HLEN) return;
    const struct ip6_hdr *header = p->payload;
    if (IP6H_NEXTH(header) != IP6_NEXTH_ICMP6 || IP6H_HOPLIM(header) != RA_HOP_LIMIT) return;
    unsigned length = IP6H_PLEN(header);
    if (length < RA_HEADER_BYTES || length > p->tot_len - IP6_HLEN) return;
    if (pbuf_get_at(p, IP6_HLEN) != ICMP6_TYPE_RA || pbuf_get_at(p, IP6_HLEN + 1) != 0) return;

    ip6_addr_t router, destination;
    ip6_addr_copy_from_packed(router, header->src);
    ip6_addr_copy_from_packed(destination, header->dest);
    if (!ip6_addr_islinklocal(&router)
        || (!ip6_addr_isallnodes_linklocal(&destination)
            && !ip6_addr_zoneless_eq(&destination, netif_ip6_addr(station, 0)))) return;
    // The IP input hook precedes normal ICMP validation. Verify the checksum
    // without consuming or changing what normal lwIP input receives.
    if (pbuf_remove_header(p, IP6_HLEN) != 0) return;
    uint16_t checksum = ip6_chksum_pseudo_partial(p, IP6_NEXTH_ICMP6, length, length, &router, &destination);
    pbuf_add_header_force(p, IP6_HLEN);
    if (checksum != 0) return;
    ip6_addr_assign_zone(&router, IP6_UNICAST, station);

    // Reject invalid option framing before applying any option in this RA.
    unsigned end = IP6_HLEN + length;
    for (unsigned offset = IP6_HLEN + RA_HEADER_BYTES; offset < end;) {
        if (end - offset < 2) return;
        unsigned size = 8u * pbuf_get_at(p, offset + 1);
        if (!size || size > end - offset) return;
        offset += size;
    }
    bool changed = false;
    for (unsigned offset = IP6_HLEN + RA_HEADER_BYTES; offset < end;) {
        unsigned size = 8u * pbuf_get_at(p, offset + 1);
        if ((size == 16 || size == 24) && pbuf_get_at(p, offset) == ND6_OPTION_TYPE_ROUTE_INFO) {
            uint8_t option[ROUTE_OPTION_BYTES];
            if (pbuf_copy_partial(p, option, sizeof(option), offset) == sizeof(option)) {
                changed |= update_route(station, &router, option);
            }
        }
        offset += size;
    }
    if (changed) {
        if (!watching_netif) {
            netif_add_ext_callback(&station_callback, station_changed);
            watching_netif = true;
        }
        routing_changed();
    }
}

int lwip_hook_ip6_input(struct pbuf *p, struct netif *inp)
{
    // Match ESP-IDF's default input hook on every interface.
    if (ip6_addr_isany(netif_ip6_addr(inp, 0))) {
        pbuf_free(p);
        return 1;
    }
    // ESP-IDF's wlanif_init_sta names the Wi-Fi station interface "st".
    if (inp->name[0] == 's' && inp->name[1] == 't' &&
        netif_is_up(inp) && netif_is_link_up(inp)) {
        read_router_advertisement(p, inp);
    }
    return 0;
}

const ip6_addr_t *lwip_hook_nd6_get_gw(struct netif *netif, const ip6_addr_t *destination)
{
    const thread_route_t *best = NULL;
    int64_t now = esp_timer_get_time();
    for (unsigned i = 0; i < MAX_ROUTES; i++) {
        const thread_route_t *route = &routes[i];
        if (route->station == netif && route->expires_us > now
            && memcmp(route->prefix, destination->addr, PREFIX_BYTES) == 0
            && (!best || route->preference > best->preference)) {
            best = route;
        }
    }
    return best ? &best->router : NULL;
}
