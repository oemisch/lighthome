Synthetic public DER certificates generated with OpenSSL for host tests only.
Test VID FFF1 and PID 8000, P-256/SHA-256, with a root, intermediate, leaf,
and unrelated same-subject root. All private keys were generated in a temporary
directory and deleted. These roots are not production trust anchors and are
never embedded in a firmware build. Tests select a time within their validity
rather than rely on the host's current clock.

The separate crl-*.der fixtures are a fresh synthetic PAA/PAI/DAC hierarchy
with direct RFC 5280 CRLs issued by each CA (empty list and one revocation
of the corresponding child certificate). Generated using OpenSSL's CA
command, with authorityKeyIdentifier and CRL Number and a seven-day
validity interval. No private keys or CA database are retained. The test
clock is relative to certificate issuance, not the current date.

The partition-*.der fixtures form a separate synthetic root/intermediate/leaf
hierarchy with signed critical IssuingDistributionPoint URI A and URI B,
a second B containing the revoked leaf, a reason-restricted A and a plain
CRL. The root has a plain CRL. Generated using OpenSSL CA CRL extensions;
all private keys and temporary CA databases were deleted.

The delegated-*.der fixtures form a separate synthetic chain with PAA and
PAI delegates, a second PAI delegate, invalid parent/key-usage/AKID/time
certificates and signed indirect CRLs for explicit/inherited issuer scope,
revocation, IDP requirements and cross-partition signer revocation. They were
generated in memory with Python cryptography (P-256/SHA-256); no private key
files were created or retained. The test clock is relative to certificate
validity. These certificates are never production trust anchors.
