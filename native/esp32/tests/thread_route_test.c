#include <assert.h>
#include <stdio.h>

#include "esp_timer.h"
#include "lwip_default_hooks.h"
#include "thread_route.h"

static int64_t now;
static unsigned flushes, frees, reject_checksum;
static void (*scheduled)(void *);
static netif_callback_fn station_status;

int64_t esp_timer_get_time(void)
{
    return now;
}

void nd6_clear_destination_cache(void)
{
    flushes++;
}

void sys_timeout(unsigned delay_ms, void (*callback)(void *), void *context)
{
    assert(delay_ms > 0 && !context && !scheduled);
    scheduled = callback;
}

void netif_add_ext_callback(netif_ext_callback_t *registration, netif_callback_fn callback)
{
    assert(registration && !station_status);
    station_status = callback;
}

unsigned ip6_chksum_pseudo_partial(struct pbuf *p, unsigned protocol, unsigned proto_len,
                                  unsigned checksum_len, const ip6_addr_t *src, const ip6_addr_t *dest)
{
    assert(pbuf_get_at(p, 0) == ICMP6_TYPE_RA && protocol == IP6_NEXTH_ICMP6);
    assert(proto_len == checksum_len && p->len >= checksum_len);
    assert(ip6_addr_islinklocal(src) && ip6_addr_isallnodes_linklocal(dest));
    return reject_checksum;
}

void pbuf_free(struct pbuf *p)
{
    assert(p);
    frees++;
}

int main(void)
{
    struct netif station = {.name = {'s', 't'}, .number = 3, .up = true, .link = true};
    struct {
        struct ip6_hdr ip;
        uint8_t ra[16], rio[16], invalid_option[8];
    } packet = {
        .ip = {.next = IP6_NEXTH_ICMP6, .hop_limit = 255, .src = {0xfe, 0x80, [15] = 1},
               .dest = {0xff, 2, [15] = 1}},
        .ra = {ICMP6_TYPE_RA},
        .rio = {ND6_OPTION_TYPE_ROUTE_INFO, 2, 64, 0, 0, 0, 0, 3, 0xfd, 0, 12},
    };
    _Static_assert(sizeof(packet.ip) == IP6_HLEN, "wire IPv6 header size");
    packet.ip.payload_len = htons(32);
    struct pbuf p = {.payload = &packet, .len = IP6_HLEN + 32, .tot_len = IP6_HLEN + 32};

    ip6_addr_t peer = {0};
    memcpy(peer.addr, packet.rio + 8, 8);
    peer.addr[3] = htonl(2);
    assert(!lwip_hook_nd6_get_gw(&station, &peer));
    assert(lwip_hook_ip6_input(&p, &station) == 1 && frees == 1);
    station.address.addr[0] = htonl(0xfe800000);
    station.address.addr[3] = htonl(5);

    // Non-station input and invalid advertisements are left to ordinary lwIP.
    struct netif other = station;
    other.name[0] = 'e';
    assert(!lwip_hook_ip6_input(&p, &other) && !lh_thread_route_count());
    packet.ip.hop_limit = 254;
    assert(!lwip_hook_ip6_input(&p, &station) && !lh_thread_route_count());
    packet.ip.hop_limit = 255;
    reject_checksum = 1;
    assert(!lwip_hook_ip6_input(&p, &station) && !lh_thread_route_count());
    reject_checksum = 0;

    packet.ip.payload_len = htons(40);
    assert(!lwip_hook_ip6_input(&p, &station) && !lh_thread_route_count());
    p.len += sizeof(packet.invalid_option);
    p.tot_len = p.len;
    assert(!lwip_hook_ip6_input(&p, &station) && !lh_thread_route_count());
    packet.ip.payload_len = htons(32);
    p.len -= sizeof(packet.invalid_option);
    p.tot_len = p.len;

    assert(!lwip_hook_ip6_input(&p, &station) && lh_thread_route_count() == 1);
    assert(p.payload == &packet && p.len == IP6_HLEN + 32 && p.tot_len == p.len);
    assert(flushes == 1 && scheduled);
    uint8_t address[16];
    memcpy(address,peer.addr,16);
    assert(lh_thread_route_hint(address)==1);
    assert(lh_thread_route_hint(NULL)==0);
    const ip6_addr_t *router = lwip_hook_nd6_get_gw(&station, &peer);
    assert(router && router->zone == 3 && ntohl(router->addr[3]) == 1);

    // No override for a different interface, link-local, or unmatched prefix.
    ip6_addr_t unmatched = peer;
    unmatched.addr[1] = htonl(1);
    assert(!lwip_hook_nd6_get_gw(&other, &peer));
    assert(!lwip_hook_nd6_get_gw(&station, &station.address));
    assert(!lwip_hook_nd6_get_gw(&station, &unmatched));

    packet.ip.src[15] = 4;
    packet.rio[3] = 8; // High preference.
    assert(!lwip_hook_ip6_input(&p, &station) && lh_thread_route_count() == 2 && flushes == 2);
    router = lwip_hook_nd6_get_gw(&station, &peer);
    assert(router && ntohl(router->addr[3]) == 4);
    packet.rio[7] = 0;
    assert(!lwip_hook_ip6_input(&p, &station) && lh_thread_route_count() == 1 && flushes == 3);
    router = lwip_hook_nd6_get_gw(&station, &peer);
    assert(router && ntohl(router->addr[3]) == 1);

    now = 3000000;
    void (*expire)(void *) = scheduled;
    scheduled = NULL;
    expire(NULL);
    assert(!lwip_hook_nd6_get_gw(&station, &peer) && !lh_thread_route_count());
    assert(flushes == 4 && !scheduled);
    assert(lh_thread_route_hint(address)==0);

    packet.rio[7] = 3;
    assert(!lwip_hook_ip6_input(&p, &station) && lh_thread_route_count() == 1);
    station_status(&station, LWIP_NSC_NETIF_REMOVED, NULL);
    assert(!lh_thread_route_count() && !lwip_hook_nd6_get_gw(&station, &peer));
    assert(lh_thread_route_hint(address)==-1);
    assert(lh_thread_route_hint((const uint8_t*)unmatched.addr)==0);
    // A different route cannot satisfy this peer, even with a nonzero count.
    packet.rio[10]++;
    assert(!lwip_hook_ip6_input(&p,&station) && lh_thread_route_count()==1);
    assert(lh_thread_route_hint(address)==-1);
    packet.rio[10]--;
    assert(!lwip_hook_ip6_input(&p,&station) && lh_thread_route_hint(address)==1);
    now+=2000000;
    assert(!lwip_hook_ip6_input(&p,&station));
    now+=1500000;
    assert(lh_thread_route_hint(address)==1);
    station_status(&station,LWIP_NSC_NETIF_REMOVED,NULL);
    assert(lh_thread_route_hint(address)==-1);
    now+=30000000;
    assert(lh_thread_route_hint(address)==0);
    puts("Thread routes: input validation, default routing, preference, withdrawal, expiry and link invalidation passed");
}
