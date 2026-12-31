#pragma once
#include "matter.h"
#include "peer_journal.h"
void lh_vault_register_console(void);
void lh_vault_autostart(void);
// Dedicated transport key. Wipe immediately after configuring TLS.
bool lh_admin_key(uint8_t out[32]);
// Caller owns config guard. Persist only during apply under maintenance lease.
bool lh_vault_prepare_remote(uint64_t base,const uint8_t *json,size_t len,bool persist);
bool lh_remote_rebind(uint64_t revision);
bool lh_vault_peer_confirmed(uint64_t node);
bool lh_vault_mobile_registration_allowed(void);
bool lh_vault_public_peers(uint64_t *local,lh_peer_ledger_t *ledger);
bool lh_vault_mobile_pair(const lh_matter_mobile_request_t *request);

// Distinct create-only accessory identity and mutable fabric snapshot.
// Both loads return <0 on failure, 0 if absent, else size.
bool lh_accessory_create(const uint8_t *data,size_t len);
int lh_accessory_load(uint8_t *out,size_t cap);
int lh_bridge_vault_load(uint8_t *out,size_t cap);
bool lh_bridge_vault_save(const uint8_t *data,size_t len);

// Separate diagnostic snapshot (1..8192 bytes). Same load convention.
// Save only when absent. Clear is idempotent and only affects the probe.
int lh_bridge_probe_load(uint8_t *out,size_t cap);
bool lh_bridge_probe_save(const uint8_t *data,size_t len);
bool lh_bridge_probe_clear(void);

bool lh_vault_allows_lab_observer(void);

// Generated gateway identity and session key, never the printed setup code.
// Load authenticates the complete record. Wipe immediately after DTLS setup.
typedef struct { char ip[16], identity[129], psk[65]; } lh_gateway_credentials_t;
bool lh_gateway_load(lh_gateway_credentials_t *out);
bool lh_remote_resume(uint64_t revision);

// Private to homekit_store.c. A single device-bound authenticated snapshot.
int lh_homekit_vault_load(uint8_t *out,size_t cap);
bool lh_homekit_vault_save(const uint8_t *data,size_t len);

// Dedicated create-only first-claim tombstone. No reset or replacement API.
bool lh_claim_unused(void);
bool lh_claim_mark_used(void);

int lh_claim_load(uint8_t *out, size_t cap);
bool lh_claim_stage(const uint8_t *data, size_t len);
bool lh_claim_committed(void);
#ifdef LIGHTHOME_HUB_BOOT_LAB
bool lh_owner_create(const uint8_t *profile,size_t size,uint64_t utc);
int lh_owner_load(uint8_t *profile,size_t cap);
bool lh_owner_floor(uint64_t *utc);
bool lh_owner_advance(uint64_t utc);
bool lh_owner_revoke(void);
#endif

// Dedicated read-only phone service. Load returns bytes, 0 when absent,
// negative on revocation, contention or invalid/unavailable storage.
// Creation and revocation are permanent. UTC is in whole seconds.
int lh_phone_load(uint8_t *out,size_t cap);
bool lh_phone_create(const uint8_t *data,size_t len,uint64_t utc);
bool lh_phone_floor(uint64_t *utc);
bool lh_phone_advance(uint64_t utc);
bool lh_phone_revoke(void);

// One opaque grant (1..128 bytes), bound to the current phone profile.
// Load returns bytes, 0 when absent, -1 if invalid, stale or unavailable.
// Explicit revoke clears only this grant, including a damaged record.
int lh_power_grant_load(uint8_t *out,size_t cap);
bool lh_power_grant_save(const uint8_t *data,size_t len);
bool lh_power_grant_revoke(void);
