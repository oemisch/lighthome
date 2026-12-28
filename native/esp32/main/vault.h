#pragma once
#include "matter.h"
#include "peer_journal.h"
void lh_vault_register_console(void);
void lh_vault_autostart(void);
bool lh_vault_peer_confirmed(uint64_t node);
bool lh_vault_mobile_registration_allowed(void);
bool lh_vault_public_peers(uint64_t *local,lh_peer_ledger_t *ledger);
bool lh_vault_mobile_pair(const lh_matter_mobile_request_t *request);
