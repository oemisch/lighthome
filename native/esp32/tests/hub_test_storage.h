// Host fixture. Persist the public certificate and claim ID across request
// workers. The encrypted device implementation is exercised by vault_test.c.
static lh_pending_t staged;
static bool committed, revoked;
static bool fail_write;
static bool lh_claim_unused(void) { return !committed; }
static bool lh_claim_committed(void) { return committed && !revoked; }
static int lh_claim_load(uint8_t *out, size_t n) {
    if (n != sizeof staged) return -1;
    if (!staged.size) return 0;
    memcpy(out, &staged, n);
    return (int)n;
}
static bool lh_claim_stage(const uint8_t *data, size_t n) {
    if (fail_write || committed || staged.size || n != sizeof staged) return false;
    memcpy(&staged, data, n);
    return true;
}
static bool lh_claim_mark_used(void) {
    if (fail_write || committed || !staged.size) return false;
    committed = true;
    return true;
}
void lh_test_revoke(void) { revoked = true; }
void lh_test_fault(int fault) { fail_write = fault != 0; }

// A fresh worker restores only durable state. The supervisor never supplies
// a peer credential or decides whether a request is authorized.
void lh_test_reload(const lh_pending_t *pending, bool owner) {
    staged = *pending;
    committed = owner;
}
void lh_test_snapshot(lh_pending_t *pending) { *pending = staged; }
