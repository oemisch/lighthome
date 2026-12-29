#pragma once

#include <arpa/inet.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t addr[4];
    unsigned zone;
} ip6_addr_t;

struct pbuf {
    void *payload;
    uint16_t len, tot_len;
};

struct netif {
    ip6_addr_t address;
    char name[2];
    unsigned number;
    bool up, link;
};

struct ip6_hdr {
    uint32_t version;
    uint16_t payload_len;
    uint8_t next, hop_limit;
    uint8_t src[16], dest[16];
};

#define IP6_HLEN 40u
#define IP6H_NEXTH(h) ((h)->next)
#define IP6H_HOPLIM(h) ((h)->hop_limit)
#define IP6H_PLEN(h) ntohs((h)->payload_len)
#define IP6_NEXTH_ICMP6 58u
#define ICMP6_TYPE_RA 134u
#define ND6_OPTION_TYPE_ROUTE_INFO 24u
#define IP6_UNICAST 0u
#define ip6_addr_zoneless_eq(a,b) (memcmp((a)->addr, (b)->addr, 16) == 0)
#define ip6_addr_eq(a,b) (ip6_addr_zoneless_eq(a,b) && (a)->zone == (b)->zone)
#define ip6_addr_copy(dst,src) ((dst) = (src))
#define ip6_addr_copy_from_packed(dst,src) do { memcpy((dst).addr, (src), 16); (dst).zone = 0; } while (0)
#define ip6_addr_assign_zone(a,type,n) ((a)->zone = (n)->number)
#define netif_ip6_addr(n,i) (&(n)->address)
#define netif_is_up(n) ((n)->up)
#define netif_is_link_up(n) ((n)->link)

static inline bool ip6_addr_isany(const ip6_addr_t *address)
{
    static const ip6_addr_t any;
    return ip6_addr_zoneless_eq(address, &any);
}

static inline bool ip6_addr_islinklocal(const ip6_addr_t *address)
{
    return (ntohl(address->addr[0]) & 0xffc00000u) == 0xfe800000u;
}

static inline bool ip6_addr_isallnodes_linklocal(const ip6_addr_t *address)
{
    const uint8_t all_nodes[16] = {0xff, 2, [15] = 1};
    return memcmp(address->addr, all_nodes, sizeof(all_nodes)) == 0;
}

#define LWIP_NSC_NETIF_REMOVED 2u
#define LWIP_NSC_LINK_CHANGED 4u
#define LWIP_NSC_STATUS_CHANGED 8u
typedef unsigned netif_nsc_reason_t;
typedef union {
    struct { unsigned state; } link_changed, status_changed;
} netif_ext_callback_args_t;
typedef int netif_ext_callback_t;
typedef void (*netif_callback_fn)(struct netif *, netif_nsc_reason_t, const netif_ext_callback_args_t *);

void nd6_clear_destination_cache(void);
void sys_timeout(unsigned delay_ms, void (*callback)(void *), void *context);
void netif_add_ext_callback(netif_ext_callback_t *registration, netif_callback_fn callback);
unsigned ip6_chksum_pseudo_partial(struct pbuf *p, unsigned protocol, unsigned proto_len,
                                  unsigned checksum_len, const ip6_addr_t *src, const ip6_addr_t *dest);
void pbuf_free(struct pbuf *p);
int lwip_hook_ip6_input(struct pbuf *p, struct netif *input);
const ip6_addr_t *lwip_hook_nd6_get_gw(struct netif *netif, const ip6_addr_t *destination);

static inline unsigned pbuf_get_at(const struct pbuf *p, unsigned offset)
{
    return ((const uint8_t *)p->payload)[offset];
}

static inline unsigned pbuf_remove_header(struct pbuf *p, unsigned length)
{
    if (length > p->len) return 1;
    p->payload = (uint8_t *)p->payload + length;
    p->len -= length;
    p->tot_len -= length;
    return 0;
}

static inline unsigned pbuf_add_header_force(struct pbuf *p, unsigned length)
{
    p->payload = (uint8_t *)p->payload - length;
    p->len += length;
    p->tot_len += length;
    return 0;
}

static inline unsigned pbuf_copy_partial(const struct pbuf *p, void *out, unsigned length, unsigned offset)
{
    if (offset > p->len || length > p->len - offset) return 0;
    memcpy(out, (const uint8_t *)p->payload + offset, length);
    return length;
}
