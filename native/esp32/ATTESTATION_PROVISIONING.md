# Production attestation provisioning — design gate

This records the trust-provider design and production acceptance gates. An
experimental on-board MainNet CRL profile (direct and one-hop delegated
signers, up to three exact URI-bound full-scope partitions per issuer) is now wired
into the local pairing commands; production and hardware validation remain
pending. Host-assisted provisioning is only an alternative design, not the
implemented or preferred enrollment workflow.
The embedded controller must retain its normal Matter cryptographic checks.
`ProductionTrust` is a fail-closed boundary, not a development-mode switch.
The existing externally commissioned lab fabric and Zigbee paths do not depend
on it, and must continue to work if attestation provisioning is unavailable.

## Trust source and boundaries

- Use the CSA production Distributed Compliance Ledger (DCL) for approved PAA
  anchors and revocation distribution points; never trust a root supplied by
  the pairing peer, an arbitrary URL, a test-network record or an unsigned
  list of alleged trusted roots.
- Validate the authoritative source, signed CRLs, issuer/serial identity,
  delegated CRL signers, freshness and coverage for the entire DAC/PAI/PAA
  chain. Missing revocation information is not equivalent to good status.
  The reference SDK's test revocation helper is not a production policy.
- Preserve the library's existing certification-declaration verification,
  rejecting test signing keys and unknown signing keys rather than silently
  extending the trust set. Signed source data and schema versions should be
  pinned/reviewed independently of the peer.
- Obtain trustworthy UTC independently of the commissioning device. An
  unauthenticated SNTP reply or a peer's attestation timestamp cannot establish
  the clock used to assess its own certificate validity. On time uncertainty,
  commissioning fails; already paired devices retain their existing policy.

## Alternative deployment: host-assisted verification, board-owned keys

If direct DCL access on the ESP is too expensive or cannot meet the verified
revocation policy, use a separately trusted administrative provisioning tool only while enrolling
new Matter devices. The board remains the operational fabric issuer and retains
its operational and CA private keys. The external tool performs expensive DCL
and CRL validation and delivers independently authenticated, short-lived trust
material. This avoids a full ledger/PKI synchronization stack on the C5 and
requires neither the Mac nor an Internet connection for ordinary lamp control.

Before implementing this option, define and approve the administrative trust
anchor and how it is provisioned. Do not invent a default signer or ship a shared
private key. A bundle covering a specific chain must bind the evidence to the
exact DER identities, board challenge, verified time, expiration, and a versioned
signature domain. The board verifies the signature with a separately provisioned
public key and rejects evidence for a different challenge, expired evidence, or
unrecognized format. A challenge is random, single-use, and only valid for a
bounded monotonic interval in the current boot. This avoids accepting a stale
bundle after a power cycle without an independently trustworthy clock.

The host is a new trust component, not a blind network proxy. Its necessary
production verification policy still needs to be implemented and reviewed.
An on-board DCL/CRL verifier could replace this provider without changing
rule routing or the owned-fabric identity. No credentials or genuine setup
codes should ever enter the host evidence bundle, argument list, or logs.

## Direct on-board alternative

Direct production DCL retrieval would eliminate the external administrative
signer, provided the board independently authenticates its HTTPS source,
validates the signed revocation evidence and has an explicitly verified
current-boot clock. TLS alone does not establish CRL coverage or freshness.
Bound connection and response limits, keep potentially blocking lookups off
the Matter polling task, and reject incomplete data rather than treating
it as trusted. Either approach retains the same `ProductionTrust` gate.

## Acceptance criteria before production deployment

1. Reject missing roots, test roots, invalid certificate chains and declarations,
   unknown or untrusted source data, revoked DAC and PAI, delegated-signer
   mismatch, missing CRL coverage, expired evidence, tampered signatures, and
   invalid/unavailable trusted UTC. These failures occur before peer issuance.
2. Reject a bundle replayed from an earlier challenge or boot, a bundle for a
   different certificate chain, and ambiguous trust roots. Do not write a new
   peer reservation on these failures.
3. Accept at least one independently checked production device chain with an
   official certification declaration and fresh authenticated evidence. Verify
   the same case on a real isolated IP-reachable Matter device; synthetic test
   roots must remain host-test-only.
4. Exercise lost responses and power loss on each commissioning journal
   transition. No failed or uncertain peer ID may be recycled. Only verified
   CASE recovery can resolve a completion-pending record.
5. Keep the existing Pi/gateway running and the lab board separate until the
   physical first-board gates pass. No eFuse write, flash erase, household
   device reset or pairing migration is implied by implementing this provider.

References for the implementation review:

- [Matter Handbook: Distributed Compliance Ledger](https://handbook.buildwithmatter.com/guides/dcl/)
- [CSA DCL source and operations](https://github.com/zigbee-alliance/distributed-compliance-ledger)
- [DCL PKI queries and revocation points](https://github.com/zigbee-alliance/distributed-compliance-ledger/blob/master/docs/transactions.md)
- [Reference SDK revocation-set tooling](https://github.com/project-chip/connectedhomeip/issues/26432)
- [Delegated CRL signer considerations](https://github.com/project-chip/connectedhomeip/issues/30646)
