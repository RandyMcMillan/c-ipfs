# PLAN_LIBVES.md — key recovery via libVES.c (DECISION: ADOPT, opt-in)

Date: 2026-12-07. Status: **decided — adopt as an optional layer**. This
document records the decision and the phases; it supersedes the exploratory
thread from the same date.

## Decision

**Adopt [libVES.c](https://github.com/vesvault/libVES.c) (Apache-2.0) as an
optional key-recovery layer. It is never a core dependency and never changes
the default storage of keys (plaintext-local, kubo form, stays the
default).** Recovery via VES is an explicit opt-in per key.

### Why adopt

- Losing the node identity today means a new peer id, dead IPNS names, and
  unreachable published content — and the key is a single plaintext file,
  exactly like kubo. Nobody in the IPFS ecosystem ships key recovery.
- Post-ed25519 migration the node identity is a 32-byte seed in kubo's exact
  form — a perfect VES item.
- libVES is the only C-native recovery-key layer with an offline mode (no
  hosted account), which fits our self-host posture; ML-KEM by default.
- The same wrapping serves blossom/nostr signing keys and `swarm.key`.

### Why opt-in (the honest costs)

- Recovery relies on the VESvault hosted service unless we self-host a VES
  server (protocol documented; ecosystem young). Opt-in keeps that a user
  choice, matching how we treat relays (delivery, not storage).
- liboqs is a new dependency, marked required-by-default upstream. We build
  `--without-oqs` initially (classical-only interoperates fine) and revisit.
- Third production dependency surface (OpenSSL/cURL we already have).

## Phases

1. **Spike — offline mode**: `ves` CLI encrypt/decrypt of a node seed in the
   multi-machine suite. No accounts, no network. Verifies the plumbing.
2. **Blosset integration**: encrypted-blob tier behind a flag (encrypt-then-
   upload; the BUD descriptor carries the vault reference). Public blobs stay
   plaintext — unique ciphertext breaks cross-user dedup, which is inherent
   and acceptable for the private tier.
3. **Recovery wiring**: `ipfs key wrap`/`recover` against `x-` domains;
   recovery-join test in the multi-machine identity battery (fresh machine
   recovers the seed and joins the mesh under the SAME peer id).
4. **Self-host decision**: run our own VES server alongside the syd1 hybrid
   relay, or document the hosted-service trade-off and stop.

## Non-goals

- No automatic wrapping at init (opt-in only).
- No VES dependency in the default build or the shipped crates.
- Encrypted blobs do not replace plaintext public blossom storage.
