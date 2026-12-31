#pragma once
#include <stddef.h>

// Lab only. The caller supplies the currently authorized leaf and pinned
// client CA, guarantees trusted system UTC and separately proves possession.
// A successful check performs no storage or authorization changes.
int lh_renew_validate(const unsigned char *old_der, size_t old_len,
                      const unsigned char *new_der, size_t new_len,
                      const unsigned char *ca_der, size_t ca_len);
