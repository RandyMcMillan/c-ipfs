# PLAN_V1 — what "v1.0.0" means for c-ipfs, and whether we're ready

Verdict up front: **not yet — but the shape of "ready" is now concrete.**
The 0.2.x line turned distribution, signing, embedding, and comms into
solved problems; v1 is about protocol depth, stability contracts, and
proof under real consumers. Proposed gate list below; each item names
its evidence.

## 1. Stability contracts (the promise v1 makes)

- [ ] **FFI surface frozen + semver.** The 54-symbol contract
  (`bindings/contract.json`, promoted from the pool's lib.rs per
  PLAN_BINDINGS) becomes the versioned ABI: additive-only in 1.x,
  removals/renames = 2.0. Evidence: contract file checked in, the
  differential harness runs against it, SONAME/version script on
  libipfs.a artifacts.
- [ ] **Repo/config format guaranteed.** Repo version 18 read/write
  stable; `ipfs config` verb exists (planned, PLAN_LONGTAIL #8);
  migration notes for anything older.
- [ ] **CLI parity floor documented.** The kubo verbs we support are
  listed with exact output-compatibility notes; deviations registered
  in docs/INTEROP.md (policy already exists — needs a final sweep).

## 2. Protocol completeness (the known holes)

- [x] **#8 DHT remainder** — K-bucket routing table (256 buckets, K=20 +
  replacements, Amino node keys) wired into `find_closest_peers` and
  lookup seeding, 48h provider TTL + dedup/refresh + locking, and removal
  of the process-global lookup lock/target globals landed 2026-12-12;
  **pipelined alpha=10 query scheduling** (`df66b6e`, with early-exit
  RST cancellation via `libp2p_yamux_stream_cancel`), **Amino IP-group
  diversity caps** (`MaxPeersPerIPGroup=3` / `PerCpl=2`), and
  **`/ipfs/lan/kad/1.0.0` listener serving** (`dcd97fe`, verified against
  Kubo 0.43.0 in both `dhtserver` and `auto` modes) landed 2026-12-12;
  3-node chain + stranger fetch green. Optional extra: kubo-as-middle-node
  chain variant.
- [ ] **#9 bitswap verification** — dedup/retry/provider-fallback
  audit against the spec; much is covered by existing gates, needs the
  verification pass and writeup.
- [ ] **NIP-11 serving** on the nostr relay port (library-ready in
  c-libnostr; wire into the ws listener's HTTP path).
- [ ] **wss in released binaries** — DONE as of the next release
  (lws per-flavor TLS, 16595b4); needs the announce-job dogfood switch
  + a wss smoke in the release leg to keep it honest.
- [ ] **Multi-machine cadence green** — the 3-machine cadence +
  DCUtR/relay suites re-run against the release candidate (last full
  pass predates the 0.2.x line).

## 3. Proof under consumers

- [ ] **gnostr-pool swap executed** — not just "swap gate green": the
  pool links libipfs.a in their build.rs and their own gates
  (cargo test --workspace, ffi_mesh, smoke) pass in their CI. This is
  the single strongest v1 signal.
- [ ] **helia interop** suite green on the release candidate.
- [ ] **kubo-interop CI** green on its new weekly schedule for 4
  consecutive weeks (no silent staleness — the failure mode we just
  fixed).
- [ ] **A third-party embedder** (anyone not us) links libipfs.a from
  a release tarball using only docs/EMBEDDING.md. Even one external
  report counts.

## 4. Quality floor

- [ ] Full `test_ipfs` battery green on the release commit (running
  now for 0.3.0).
- [ ] ASan/UBSan clean pass on the daemon + FFI harness (recipes in
  docs/DEBUGGING.md; the SIGBUS-on-shared-LMDB class documented).
- [ ] Fuzzers (fuzz/) run in CI on a schedule with a seed corpus.
- [ ] The flavor matrix is CI-covered: HAS_LSQUIC and OpenSSL builds
  both compile+test (the chacha20/EVP miss, the BoringSSL-archive miss,
  the event_gen link libs, and the lws genhash/genrsa opaque-struct
  failures ALL came from single-flavor blindness). Known blocker for
  the OpenSSL-flavor-Linux leg: the vendored lws's OpenSSL-3 feature
  detection never gates its 1.0-era code paths (HMAC_CTX/RSA by-value,
  EVP_MD_CTX_destroy) — needs either upstream lws or real check wiring;
  Act CI builds the shipped HAS_LSQUIC flavor until then.

## 5. Distribution & ops (done — keep green)

- [x] 4-platform signed/notarized/cosign releases + checksums +
  nostr announcements (v0.2.5+).
- [x] Homebrew tap; pkg/dmg installers; static self-contained binaries.
- [x] libipfs.a embed package with link+run gate.
- [x] Release runbook: docs/SIGNING.md, EMBEDDING.md, DEBUGGING.md,
  AGENTS.md comms section.

## Sequencing to v1

1. v0.3.0 (this week): chacha20 fix + full battery + wss releases.
2. 0.3.x: #8 K-buckets, #9 audit, NIP-11, `ipfs config`, announce
   dogfood + wss smoke, pool swap executed with them.
3. 0.4.x (or 1.0-rc.1): contract freeze + semver plumbing, ASan/fuzz
   floor, multi-machine cadence, 4 weeks of green scheduled CI.
4. **v1.0.0** when every box above is checked on one commit, and the
   release announcing it is itself retrievable on nostr (eat the
   whole dogfood).

## Kubo tracking note (asked 2026-12-06)

Latest kubo is v0.43.2 (2026-11-24); our conformance profile targets
v0.43.0 — two patch releases behind on the same minor line. Patch
releases don't move protocol behavior; staying on the v0.43 profile is
correct. When 0.44 lands, bump the profile deliberately (profile file
+ interop matrix + a CI pass), not reactively.

## Interop gap found 2026-12-06: rust-libp2p noise

The rust wire-oracle test (rust/cipfs/tests/wire_oracle.rs, #[ignore]d)
found c-ipfs v2 does not complete a noise handshake with rust-libp2p in
EITHER direction — rust closes right after /noise selection (forward) and
its own dial to our listener never lands (reverse). go-libp2p and
js-libp2p interop fine, so this is strictness rust exposes: suspect
handshake message framing or identity-payload/signature handling, not the
ciphersuite (both are Noise_XX_25519_ChaChaPoly_SHA256). Gnolar: the
gnostr ecosystem runs rust-libp2p 0.54 — this gap blocks native gnostr
p2p interop and is a v1 gate under "proof under consumers". Debug path:
--ignored + DEBUG_NOISE=true on our side, tracing-subscriber on theirs.
