# SECURITY_AUDIT.md — concern register & audit prep

Purpose: the working document for security audits (multi-agent or human).
Auditors file concerns here; maintainers triage per the workflow below.
Date opened: 2026-12-07.

## Binding design objective

No new dependencies: primitives come only from the in-tree stack
(OpenSSL/BoringSSL EVP, vendored secp256k1); hand-rolled constructions are
permitted only against published test vectors; all new cryptography ships
with those vectors plus rust-crate oracles where specs are thin
(docs/PLAN_KEYS.md, AGENTS.md conventions).

## Primitive inventory (baseline — augment, don't restart)

Legend: [EVP] = OpenSSL/BoringSSL EVP (upstream CT-vetted) · [VEND] =
vendored lib with upstream CT work · [HAND] = our code / audit target.

| Surface | Algorithms | Where | Impl | CT notes |
|---|---|---|---|---|
| Node identity | ed25519 sign/verify, X25519 | repo/config/identity.c, c-libp2p v2 crypto/ed25519.c | [EVP] | raw-key EVP API; CT per upstream |
| Noise XX | X25519, ChaCha20-Poly1305, SHA256, HKDF | c-libp2p v2 conn/noise.c | [EVP] DH/AEAD; [HAND] transcript hashing (public data) | verify AEAD tag check is EVP (not memcmp) — FIRST audit check |
| Peer verify | ed25519/secp256k1/ECDSA-P256/RSA | c-libp2p v2 crypto/verify.c | [EVP]/[VEND secp] | — |
| Nostr events | secp256k1 (Schnorr) | nostr/*, c-libnostr, cmd/c-gnostr | [VEND secp] | upstream CT; schnorrsig module |
| NIP-44 DMs | ChaCha20 (+HKDF) | nostr/nip44.c | verify: [EVP] or [HAND] chacha20.c — CHECK and record | roundtrip-gated today; vector coverage owed |
| IPNS records | identity sig (ed25519/RSA) | namesys/publisher.c, verify.c | [EVP] via repo_config_identity_sign | — |
| Pubsub gossip | ed25519/RSA signing | core/pubsub.c | [EVP] via helpers | seqno synthesis uses getrandom (not secret-critical) |
| Secio (legacy) | RSA/AES/mbedtls | security/*, c-libp2p thirdparty/mbedtls | [VEND mbedTLS] | KNOWN non-CT corners: RSA blinding, AES tables (cache timing); acceptable ONLY because secio is legacy — auditors: flag any non-legacy use |
| Keystore (future) | scrypt/argon per NIP-49 | queued (PLAN_KEYS P1) | [EVP_PBE_scrypt] | vectors: RFC 7914 |
| BIP39/85 (future) | PBKDF2-HMAC-SHA512, HMAC | queued (PLAN_KEYS P0) | [EVP] + ~30-line mod-add [HAND] | vectors: official BIP39/85 suites |

Known [HAND] items owed vectors before ship: BIP85 mod-add, HChaCha20
(XChaCha nonces) if NIP-49 needs 24-byte nonces, SPAKE2 (P5 — strictest
discipline; subtle protocol, rust oracle required).

## Constant-time verification plan (dudect matrix)

Compiler optimizations CAN break constant-time code: autovectorization of
secret-dependent loops, branches synthesized from bitwise-select chains,
dead-code-eliminated dummy ops, LTO cross-module exposure, and secret-
dependent x86 `div`. Measurement, not hope:

- Harness: dudect-style t-test over timing distributions per operation.
- Operations: x25519 DH, ed25519 sign/verify, secp256k1 sign/verify,
  noise decrypt (tag path), nip44 encrypt/decrypt, RSA sign (legacy).
- Matrix: gcc-13 / clang-15+ × darwin-arm64, darwin-x86_64,
  linux-gnu (glibc), linux-musl × -O0/-O2/-O3 × LTO on/off.
- Our modules ship -O0; vendored libs build -O2 via their own systems —
  the matrix covers the combinations.
- Gate: new crypto does not merge without its dudect run attached
  (same discipline as test vectors).

## Concern register

| # | Concern | Severity | Status | Notes |
|---|---|---|---|---|
| 1 | mbedTLS non-CT corners reachable outside legacy secio | medium | watch | verify no v2 path links mbedtls |

(Add rows auditor-side; maintainers triage below.)

## Triage workflow

Every concern lands in exactly one bucket:
- **real** → fix + regression test + dudect/vector evidence; row moves to
  status `fixed` with the commit.
- **false positive** → documented rationale; status `closed (fp)`; the
  rationale must reference code, not assertion.
- **upstream** → report to the vendored project + pin our version;
  status `upstream` with the report link.

Same discipline as the interop-shim register (docs/INTEROP.md): any
deliberate accommodation is recorded in the same commit that introduces it.
