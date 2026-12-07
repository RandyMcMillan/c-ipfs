# PLAN_KEYS.md — node & blossom key management (umbrella plan)

Date: 2026-12-07. Supersedes the exploratory libVES thread; the libVES
adoption decision is preserved below as one component of a broader plan.

## Decisions

1. **libVES.c: ADOPT as an optional recovery layer** (unchanged verdict) —
   opt-in per key, plaintext-local kubo-form storage stays the default.
2. **OS keystores + PKCS#11: ADOPT** for local key protection (theft model).
3. **NIP-49 ncryptfile: ADOPT** as the passphrase-wrapped portable key
   format (ecosystem-native; wraps node seeds, blossom/nostr keys).
4. **NIP-46 bunker remote signing: ADOPT** as a blossom auth model (key
   never held by the client) and a recovery posture.
5. **SPAKE2 pairing: ADOPT** for serviceless device-to-device key transfer.
6. **Shamir SSS: REJECTED** (explicit user decision). Rationale on record:
   share custody/rotation burden across device and contact churn, and the
   chosen set covers the threat models better — password-wrapped backups
   (NIP-49), theft resistance (keystores/tokens), key-never-held (NIP-46),
   and trust-chain recovery (libVES) — without splitting secrets.

Non-goals throughout: no automatic wrapping at init; no key material ever
required by the default build or the shipped crates; encrypted/private
blossom tiers never replace public plaintext storage.

## Components & phases

### P1 — NIP-49 ncryptfile wrap/unwrap (smallest, first)
`ipfs key wrap/unwrap` over node seeds and `nostr.key`, producing/consuming
NIP-49 ncryptfiles. Zero new concepts for users; interops with nostr
tooling. Recovery strength = passphrase. Lands in the multi-machine battery
as the backup/restore leg.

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

### P6 — libVES recovery network (as decided)
Offline spike → encrypted blossom tier → recovery wiring (`x-` domains) →
self-host decision (now framed against P2-P5: self-hosting a VES server is
one recovery option among several, not the only path).

## Where this shows up
- `rust/`: `keyring` crate for the rust bins' own config secrets.
- `docs/INTEROP.md`: ncryptfile/NIP-46 interop notes as they land.
- Security-audit prep: each new surface (KDF params, keystore boundaries,
  NIP-46 transport auth) joins the primitive inventory.
