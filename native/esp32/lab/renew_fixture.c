// Host only. Reuse the firmware signer without exporting it to production.
#ifdef ESP_PLATFORM
#error "Simulator fixture only"
#endif
#include "../main/hub_claim.c"
#include "renewal.h"

// Serialized caller supplies a verified TLS peer and trusted time. Candidate
// stays outside the owner record until confirmed on its own mTLS connection.
// The caller must persist the resulting record atomically BEFORE replying.
int lab_offer(const lh_hub_grant_t *ca, const uint8_t *peer, size_t n,
              const uint8_t *csr, size_t len, lh_pending_t *next)
{
    uint8_t id[32];
    if (!lh_claim_authorized(peer, n) || !csr || !len || len > 768 ||
        mbedtls_sha256(csr, len, id, 0) || memcmp(id, staged.id, sizeof id)) return 0;
    lh_pending_t proposal = *next;
    if (!proposal.size) {
        proposal = staged;
        if (!issue_leaf(ca, csr, len, &proposal)) return 0;
    }
    if (proposal.size > LH_CLAIM_MAX || memcmp(proposal.id, id, sizeof id) ||
        !lh_renew_validate(peer, n, proposal.leaf, proposal.size,
                           ca->issuer_certificate, ca->issuer_len)) return 0;
    *next = proposal;
    return 1;
}

// A committed retry is acknowledged only for the exact active leaf.
int lab_commit(const lh_hub_grant_t *ca, const uint8_t *peer, size_t n,
               const lh_pending_t *next, uint64_t now, uint64_t issued)
{
    if (!lh_claim_committed() || !peer || !n || n > LH_CLAIM_MAX) return 0;
    if (!next->size) return lh_claim_authorized(peer, n);
    if (!issued || now < issued || now - issued >= 600 ||
        n != next->size || memcmp(peer, next->leaf, n) ||
        memcmp(staged.id, next->id, sizeof staged.id) ||
        !lh_renew_validate(staged.leaf, staged.size, peer, n,
                           ca->issuer_certificate, ca->issuer_len) || fail_write) return 0;
    staged = *next;
    return 1;
}
