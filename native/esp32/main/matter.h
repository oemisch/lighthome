#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#define LH_CERT_MAX 400
typedef struct {
    uint64_t local_node, peer_node;
    uint32_t scope;
    uint16_t endpoint, vendor, port, root_len, noc_len, icac_len;
    uint8_t action; // 0 read, 1 off, 2 on
    uint8_t address[16], key[32], ipk[16];
    uint8_t root[LH_CERT_MAX], noc[LH_CERT_MAX], icac[LH_CERT_MAX];
    uint64_t target_node;
    uint16_t target_port,target_endpoint;
    // Action 14 uses position for a one-shot probe (0 none, 1 loopback, 2 Zigbee).
    uint8_t target_position,target_profile; // 0 none, 1 white, 2 level, 3 outlet
    uint8_t target_address[16];
} lh_matter_request_t;
void lh_matter_register_console(void);
_Static_assert(sizeof(lh_matter_request_t) == 1336, "Matter ABI size");
_Static_assert(offsetof(lh_matter_request_t, root) == 97, "Matter ABI layout");
bool lh_matter_route_busy(void);
bool lh_matter_maintenance_begin(void);
void lh_matter_maintenance_end(void);
int lh_matter_net_test(int fd, uint16_t port);
int lh_matter_run(const lh_matter_request_t *request, int fd);
bool lh_matter_prompt_identity(lh_matter_request_t *r);
bool lh_matter_validate_identity(const lh_matter_request_t *r);
bool lh_matter_start_saved(const lh_matter_request_t *r);
bool lh_matter_owned_fabric(lh_matter_request_t *r, uint8_t issuer[32], bool create);
// Hidden-prompt board-owned operations. True means queued, not paired.
// The worker copies all input before returning; caller can wipe its record.
bool lh_matter_pair(const lh_matter_request_t *r,const uint8_t issuer[32],uint64_t recover,uint8_t mode);

#define LH_MOBILE_ID_SIZE 33
#define LH_MATTER_INVENTORY_MAX 32
typedef enum {PAIR_IDLE, PAIR_RUNNING, PAIR_SUCCEEDED, PAIR_FAILED, PAIR_CANCELLED} lh_pair_state_t;
typedef enum {PAIR_NETWORK, PAIR_WIFI, PAIR_THREAD, PAIR_INSPECT, PAIR_RECONCILE} lh_pair_mode_t;
typedef struct {uint16_t endpoint; uint8_t flags, profile;} lh_matter_endpoint_t;
typedef struct {
    lh_pair_state_t state;
    uint8_t mode, stage, trust_step, endpoint_count;
    bool cancel_requested;
    uint64_t node;
    int64_t finished_at;
    lh_matter_endpoint_t endpoints[LH_MATTER_INVENTORY_MAX];
} lh_matter_operation_t;
typedef struct {
    const char *id, *setup;
    const uint8_t *network, *password;
    size_t network_len, password_len;
    uint64_t node;
    lh_pair_mode_t mode;
} lh_matter_mobile_request_t;
bool lh_matter_pair_mobile(const lh_matter_request_t *r,const uint8_t issuer[32],
                           const lh_matter_mobile_request_t *request);
bool lh_matter_operation(const char *id,lh_matter_operation_t *out);
bool lh_matter_cancel_operation(const char *id);
bool lh_admin_stop(void);
void lh_admin_masks(unsigned *lamps,unsigned *wheels);
bool lh_admin_live_revision(uint64_t revision);
bool lh_admin_live_slot(uint64_t revision,unsigned slot);
