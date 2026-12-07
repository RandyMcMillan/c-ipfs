# PLAN_KEYS.md — node & blossom key management (umbrella plan)

Date: 2026-12-07.

## Decisions

1. **OS keystores + PKCS#11: ADOPT** for local key protection (theft model).
2. **NIP-49 ncryptfile: ADOPT** as the passphrase-wrapped portable key
   format (ecosystem-native; wraps node seeds, blossom/nostr keys).
3. **NIP-46 bunker remote signing: ADOPT** as a blossom auth model (key
   never held by the client) and a recovery posture.
4. **SPAKE2 pairing: ADOPT** for serviceless device-to-device key transfer.
5. **libVES.c: NOT ADOPTED.** (User correction — earlier drafts of this
   document recorded "ADOPT" unilaterally; that was wrong.) Status: one
   evaluated option among several, no commitment, no dependency, no work
   planned. If it ever comes back, it competes on merit against the
   adopted set below.
6. **Shamir SSS: REJECTED** (explicit user decision). Rationale on record:
   share custody/rotation burden across device and contact churn, and the
   chosen set covers the threat models better — password-wrapped backups
   (NIP-49), theft resistance (keystores/tokens), key-never-held (NIP-46),
   and deterministic phrase-based derivation (BIP39/85, see P0) — without
   splitting secrets or taking a hosted-service dependency.

Non-goals throughout: no automatic wrapping at init; no key material ever
required by the default build or the shipped crates; encrypted/private
blossom tiers never replace public plaintext storage.

## Design objective (binding)

**No new dependencies.** Every primitive comes from the in-tree stack:
OpenSSL/BoringSSL EVP (SHA-2, HMAC, PBKDF2, scrypt via `EVP_PBE_scrypt`,
ChaCha20-Poly1305, ed25519, X25519), vendored libsecp256k1, and — only
where no in-tree primitive exists — a small hand-rolled construction
(HChaCha20 for XChaCha nonces, BIP85's mod-add) that MUST be validated
against published test vectors. If a design can't be built this way, the
design changes, not the dependency list. Rust code may use crates as
needed (oracle pattern already established; each addition weighed).

**All cryptography is tested against known test vectors.** Official BIP39
and BIP85 vectors, NIP-49 vectors, RFC 7914 scrypt vectors, and cross-
implementation oracles (rust crates) where a spec's vectors are thin.
A construction without vectors is a construction not shipped.

## Components & phases

### P0 — BIP39/BIP85 phrase-based derivation (something-you-know recovery)
BIP39 mnemonic ↔ seed (SHA-256 + PBKDF2-HMAC-SHA512 via EVP, 2048-word
embedded list, ASCII-constrained with clear errors — full NFKD deferred to
the rust side). BIP85 private-only derivation (HMAC-SHA512 + one 256-bit
mod-add; no EC point math needed) producing: the node ed25519 seed, nostr
secp256k1 keys, and swarm.key at documented paths. Vectors from the BIP39/
BIP85 test suites; hardened-index edge cases (IL ≥ n → advance) tested.
First because it underpins P1's backup UX and is pure math.

### P1 — NIP-49 ncryptfile wrap/unwrap
`ipfs key wrap/unwrap` over node seeds and `nostr.key`, producing/consuming
NIP-49 ncryptfiles. Recovery strength = passphrase; the file must be kept.
Lands in the multi-machine battery as the backup/restore leg.

### P2 — OS keystores (A)
Keyring dispatch: Keychain on macOS (Security.framework — already linked
for TLS), libsecret on Linux (optional dep), DPAPI on Windows (with the
Windows port). Servers (syd1, containers) keep file+perms — keystores
protect against file theft, not root; that limitation is documented, not
hidden.

### P3 — PKCS#11 provider support (A)
Node key referenced by PKCS#11 URI; sign via token (softHSM, YubiKey PIV,
TPM modules). Key never enters process memory. Start with a design note +
softHSM spike; full wiring follows real operator demand.

### P4 — NIP-46 bunker remote signing for blossom
Third blossom auth model beside nostr-event auth (kind-24242) and the
queued SSH-sig mode: the signing key lives in a signer; clients request
signatures over NIP-46; recovery = signer backup (which can itself be
P1-wrapped). Ties directly into the blossom access-handling work.

### P5 — SPAKE2 device pairing (D)
Serviceless PAKE transfer of wrapped keys to a new device — powers the
"new machine joins the mesh with the same identity" flow in the
multi-machine battery without any escrow.

## Where this shows up
- `rust/`: `keyring` crate for the rust bins' own config secrets.
- `docs/INTEROP.md`: ncryptfile/NIP-46 interop notes as they land.
- Security-audit prep: each new surface (KDF params, keystore boundaries,
  NIP-46 transport auth) joins the primitive inventory.
