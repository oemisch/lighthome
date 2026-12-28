#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#define LH_PEER_CAP 64
#define LH_PEER_RESERVED 1
#define LH_PEER_COMPLETION_PENDING 2
#define LH_PEER_CONFIRMED 3
typedef struct {uint64_t node;uint16_t vid,pid;uint8_t state,reserved[3];} lh_peer_entry_t;
typedef struct {uint64_t count;lh_peer_entry_t entries[LH_PEER_CAP];} lh_peer_ledger_t;
_Static_assert(sizeof(lh_peer_entry_t)==16 && sizeof(lh_peer_ledger_t)==1032,"Peer journal ABI");
bool lh_peer_ledger_valid(const lh_peer_ledger_t *l,uint64_t local);
uint64_t lh_peer_ledger_reserve(lh_peer_ledger_t *l,uint64_t local,uint16_t vid,uint16_t pid);
bool lh_peer_ledger_lookup(const lh_peer_ledger_t *l,uint64_t local,uint64_t node,lh_peer_entry_t *out);
bool lh_peer_ledger_transition(lh_peer_ledger_t *l,uint64_t local,uint64_t node,uint8_t next);
// Called only by exclusive commissioning owner. Root certificate binds
// this operation to the active board-owned fabric (not an imported fabric).
uint64_t lh_vault_peer_reserve(uint64_t local,const uint8_t *root,size_t len,uint16_t vid,uint16_t pid);
bool lh_vault_peer_lookup(uint64_t local,const uint8_t *root,size_t len,uint64_t node,lh_peer_entry_t *out);
bool lh_vault_peer_transition(uint64_t local,const uint8_t *root,size_t len,uint64_t node,uint8_t next);
