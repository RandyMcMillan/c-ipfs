# PLAN_GIT_FORGES — Radicle (`rad://`), GRASP / gitworkshop.dev, Hashtree / Iris Git, and flaky-network Nostr

Status: research + phased plan (updated 2026-12-12 with Hashtree / Iris Git,
ngit 3.3.0, cross-forge feature matrix, WASM forge edge, and flaky-network
Nostr outbox).
References:
- Radicle Heartwood protocol guide: <https://radicle.dev/guides/protocol/>
- Radicle updates / security disclosures: <https://radicle.dev/> (1.10.3, 2026-09-08)
- gitworkshop.dev: <https://gitworkshop.dev/> and <https://gitworkshop.dev/about>
- ngit 3.3.0: <https://ngit.dev/install> and <https://github.com/DanConwayDev/gitworkshop>
- Iris Git / Hashtree: <https://git.iris.to/>,
  <https://git.iris.to/iris-git-vs-github.html>,
  <https://git.iris.to/quickstart.html>, and
  <https://docs.rs/git-remote-htree>
- Git Nostr internals (GRASP vs post-push 30618, `GIT_PROTOCOL_FROM_USER=0`):
  <https://purplekarrot.net/blog/git-nostr-tools.html>
- Local reference fork: `../gnostr/ngit` and `../gnostr/git-helpers`

## 1. What Radicle Heartwood actually is

Radicle (Heartwood, v1.10.3 at time of writing) is a sovereign P2P code
forge built on plain Git plus three Radicle-specific layers:

1. **Identity & repository naming**
   - Node ID (NID): Ed25519 public key encoded as `did:key:z6Mk…`.
   - Repository ID (RID): Git blob SHA-1 of the canonical JSON identity
     document stored at `refs/rad/id`, base58btc-encoded as
     `rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5`.
   - The identity document lists delegate DIDs and a signature `threshold`
     required to advance the canonical default branch.
2. **Storage layout & `rad://` URLs**
   - One bare Git repository per RID under `<storage>/<rid>`.
   - Each peer's refs live in a Git namespace:
     `refs/namespaces/<nid>/refs/{heads,tags}/…`.
   - Signed refs live at `refs/rad/sigrefs` (a signed blob listing every
     ref + OID in that peer's namespace).
   - Social artifacts ("Collaborative Objects", COBs) are Git commit-DAG
     CRDTs under `refs/cobs/xyz.radicle.{issue,patch,id}/…`.
   - `rad://<rid>[/<nid>]` is resolved by `git-remote-rad`: with a NID it
     reads/writes that peer's namespace; without one it resolves the
     canonical delegate-threshold state.
3. **Network wire protocol**
   - Bespoke P2P gossip (Node Announcement, Inventory Announcement, Refs
     Announcement) over **Noise XK** (static key = NID).
   - Git fetch/upload-pack streams are multiplexed as frames inside the
     same Noise XK session.
   - Hardcoded bootstrap nodes: `iris.radicle.network`, `rosa.radicle.network`.

### Security caveat (2026)

On 2026-09-23 Radicle disclosed a severe network-protocol vulnerability in
which private repositories could be sent in cleartext; the transport
encryption section of the official protocol guide is currently removed
pending a protocol fix. Radicle also disclosed a signed-references
vulnerability in March 2026. Any native wire implementation would be
chasing a moving, recently-broken bespoke protocol.

## 2. Should c-ipfs implement `rad://`?

**Recommendation: do NOT reimplement Radicle's bespoke Noise XK gossip
wire protocol in C.** We already have a stronger, multi-implementation
stack for every layer Radicle built by hand:

| Radicle layer | Existing c-ipfs equivalent |
|---|---|
| `did:key` Ed25519 node identity | libp2p PeerID + Nostr secp256k1 npub |
| Noise XK + custom framing | libp2p v2 Noise + Yamux / QUIC / WSS |
| Inventory & Refs gossip | NIP-34 kinds 30617/30618 + gossipsub + NIP-77 Negentropy |
| Multiplexed Git fetch | `git-remote-ipfs` / `git-remote-ipns` + CAR over Bitswap/HTTP |
| COB Git-DAG CRDTs (issues/patches) | NIP-34 patches/issues/PRs + `docs/PLAN_GIT_NOTES_CHAT.md` |

**Do build a bridge instead (Phase R1, small and useful):**

- A `rad://` import/export verb (`c-ipfs git rad-import <path-or-url>`)
  that reads a local Radicle storage repo (`<storage>/<rid>`), verifies
  `refs/rad/sigrefs` and the `refs/rad/id` RID self-hash, snapshots the
  canonical + namespace refs into a CAR, and announces it as NIP-34
  kind 30617 + kind 1064.
- Optionally a thin `git-remote-rad` shim that delegates to an installed
  `radicle-node` HTTP daemon when present (never reimplementing its wire
  protocol), so `git fetch rad://…` can fall back to IPFS seeds when all
  Radicle seeds are offline.
- Borrow two Radicle ideas that fit our design cleanly:
  1. **Signed-refs verification** on every git snapshot (`sigrefs` ↔
     NIP-34 kind 30618 signed state + signed git notes).
  2. **Delegate-threshold canonical refs** (maps naturally onto our PIP
     quorum kinds 39081/39082 and `docs/BFT_TIME.md` consensus notes).

## 3. What gitworkshop.dev + GRASP + `../gnostr/ngit` already do

- **NIP-34** defines the collaboration events: 30617 (repo announcement,
  including `clone` URLs and `maintainers`), 30618 (repo state), 1617
  (patch), 1621 (issue/PR), 1630–1633 (status), 10317 (GRASP server list),
  plus `nostr://<npub|nip05|naddr>/<identifier>` clone URLs.
- **GRASP** ("Git Relays Authorized Signed Pushes") is a single origin
  that serves BOTH a Nostr WebSocket relay and Git smart-HTTP
  (`https://<host>/<npub>/<repo>.git`). Pushes authenticate with a NIP-98
  kind 27235 `Authorization: Nostr <base64>` event signed by a maintainer
  key listed in the repo's kind 30617 announcement.
- **gitworkshop.dev** is a browser client over NIP-34 + GRASP: sparse,
  bandwidth-efficient repo browsing, issues, PRs, code review, and
  multi-server redundancy with no GitHub account.
- **Our `../gnostr` fork** (`gnostr-ngit` + `gnostr-git-helpers`) already
  has:
  - `ngit` + `git-remote-nostr` (`nostr://` URL parsing, GRASP detection,
    Happy Eyeballs RFC 8305, adaptive relay timeouts, LMDB caches);
  - `git-remote-blossom`, `git-remote-nostr`, `git-remote-ipfs`,
    `git-remote-pkarr`, `git-remote-tor`;
  - `gnostr-legit` PoW-mined commits + NIP-13/NIP-34 event composition.

## 4. Gap analysis — what c-ipfs already has vs what is missing

Already in c-ipfs (shipped and tested):

- `git-remote-ipfs` and `git-remote-ipns` in both C and Rust
  (`rust/cipfs/src/git_remote_engine.rs`), multi-machine tested.
- NIP-34 event kinds documented in `docs/nip-ipfs.md` (30617, 30618,
  1617, 1621, 1630–1633, 10317).
- Blossom BUD-01 (`core/blossom.c`) differential-tested against
  `blossom-rs` (`rust/cipfs/tests/bud_oracle.rs`).
- NIP-01/11/50/65/77 relay + crawler + CAR store snapshots + Bitswap
  pin-on-fetch.

Missing if we want gitworkshop-class functionality in c-ipfs:

1. **GRASP server endpoint on the c-ipfs relay (highest leverage).**
   Serve `/<npub>/<repo>.git/info/refs`, `git-upload-pack`, and
   `git-receive-pack` from a bare repo under `<repo>/git/<npub>/<name>.git`.
   Verify kind 30617 maintainer membership and kind 27235 `Authorization:
   Nostr` on push. On accepted push, export a CAR snapshot, pin it, and
   publish kind 30618 + kind 1064 so every push becomes content-addressed
   and Bitswap-replicable.
2. **`nostr://` clone resolution in `git-remote-ipfs` / `cipfs git`.**
   Resolve kind 30617 via our own Nostr client, prefer `ipfs://` / gateway
   CAR URLs in `clone`, and fall back to GRASP HTTPS URLs.
3. **Browser git explorer on `docs/wasm/` (Phase B tie-in).**
   Combine the WASM DAG-CBOR/CAR codec with a JS git object reader (or
   WASI git) against GRASP smart-HTTP or `/ipfs/<root>/` gateway paths —
   the same bandwidth-efficient sparse browsing gitworkshop.dev does,
   but backed by content-addressed snapshots.
4. **Interop gate against `ngit` / `ngit-grasp` and Radicle.**
   Differential test: `ngit` push → c-ipfs GRASP → `git clone` via
   `git-remote-ipfs`; and Radicle `rad` repo → `rad-import` → CAR → Kubo
   `ipfs dag get` / `ipfs cat`.

## 5. Sequenced plan

- **Phase R1 (research → small bridge):** document + implement
  `rad-import` of a local Radicle storage RID (verify `refs/rad/id` SHA-1
  → `rad:<base58>` and `refs/rad/sigrefs`, export CAR, publish 30617/1064).
- **Phase G1 (GRASP read path):** serve `info/refs` + `git-upload-pack`
  from `<repo>/git/<npub>/<name>.git` alongside NIP-11 on the relay HTTP
  listener; announce kind 30617 `clone` URLs.
- **Phase G2 (GRASP push path):** kind 27235 NIP-98 auth + kind 30617
  maintainer check on `git-receive-pack`; post-receive CAR snapshot +
  kind 30618/1064 publish.
- **Phase G3 (`nostr://` + browser + interop):** `nostr://` resolution in
  `cipfs` git helper; `docs/wasm/` repo browser over gateway/GRASP;
  CI interop gate against `../gnostr/ngit` and `blossom-rs`.

## 6. Iris Git / Hashtree (`htree://`) — how it works and how we support it

`git.iris.to` is a **browser client**, not a smart-HTTP Git server: there is
no `git push https://git.iris.to/...`. Publishing to Iris Git means pushing a
`htree://` URL with `git-remote-htree`, which stores Git objects in
**Hashtree** (a Merkle chunk tree with Convergent Key Hash encryption) on
**Blossom** blob servers (e.g. `https://upload.iris.to`) and publishes a
signed mutable Nostr root event pointing at the tree CID.

- **URL grammar:** `htree://<npub|petname|self>/<repo-name>[#link-visible|#private|#k=<64-hex>]`.
- **Visibility / CHK modes** (from `git-remote-htree`):
  1. *Unencrypted:* plain content hash; anyone with the hash reads it.
  2. *Public (default):* CHK-encrypted chunks, `["key", "<hex>"]` in the event.
  3. *Link-visible:* CHK + XOR mask, `["encryptedKey", XOR(key, secret)]`;
     reader needs `#k=<secret>`.
  4. *Private:* CHK key wrapped with NIP-44 to self (`selfEncryptedKey`).
- **Mutable naming:** `<npub>/<repo>` resolves via a signed Nostr event to the
  current root CID; `<cid>` URLs are immutable. Hashtree release directories
  use a `release.json` manifest (`tauri-plugin-hashtree-updater` resolves
  `htree://<npub>/.../latest` this way).
- **Caveat:** Hashtree's own README notes the written spec is still a draft;
  treat `mmalmi/hashtree` (`rust/`) as a read-only differential oracle, just
  like `nostril` and `blossom-rs`.

### 6a. Tooling to push tagged c-ipfs releases to `git.iris.to`

Two tracks (bridge first, native second):

- **Track 1 — release mirror script (`scripts/publish_release_iris.sh`):**
  opt-in step in the release ritual (and optional `release.yml` job using a
  dedicated `IRIS_NOSTR_SECKEY` secret) that:
  1. Adds `htree://self/c-ipfs` (or the repo's `npub`) as a remote and pushes
     the signed release tag + `master` via `git-remote-htree` (public mode,
     Blossom endpoint `https://upload.iris.to`).
  2. Uploads the signed release tarballs (`.tar.gz`, `.pkg`, `.dmg`,
     `SHA256SUMS`, cosign bundles) to Blossom (BUD-02) under
     `releases/c-ipfs/<tag>/` plus a `release.json` manifest, and publishes a
     Nostr kind 1064 / NIP-33 `d=c-ipfs-release-<tag>` event with the root CID.
  3. Verifies from an independent profile (`htree` fetch + SHA-256 check)
     before reporting success — never trust a single Blossom/relay 200.
- **Track 2 — clean-room C `htree://` support in c-ipfs:**
  implement Hashtree's chunk/Merkle + CHK modes in C (`nostr/htree.c`) on top
  of our existing Blossom client (`core/blossom.c`), NIP-44 (`nostr/nip44.c`),
  and Nostr client (`nostr/nostr_client.c`), plus a `git-remote-htree` C shim
  in `cmd/` (and `cipfs git` in Rust). Differential-test chunking, CHK
  encryption, and link-visible XOR vectors against `mmalmi/hashtree` so
  `git clone htree://...` and `git push htree://...` work with zero Rust
  dependency.

## 7. `ngit` (3.3.0) and `gitworkshop.dev` — refined protocol notes

- **`ngit` + `git-remote-nostr`** (`cargo install ngit`, macOS universal /
  Linux glibc + musl / Windows): `ngit init` publishes kind 30617; pushing a
  `pr/<name>` branch auto-opens a kind 1618 PR; `ngit update` verifies signed
  release assets against signed repository state (kind 30618).
- **GRASP vs post-push 30618:** GRASP servers require a valid kind 30618
  state event *before* accepting `git-receive-pack` (NIP-98 kind 27235 auth);
  `ngit` / `git-nostr` can publish 30618 *after* pushing to a plain Git
  remote. Our GRASP server (Phase G2) must accept both orderings: validate
  the incoming ref transaction directly against kind 30617 maintainer keys +
  NIP-98, then write the resulting 30618 ourselves on receive.
- **`GIT_PROTOCOL_FROM_USER=0` trap:** Git disables non-built-in remote
  helpers for URLs discovered from network announcements unless
  `protocol.ipfs.allow=always`, `protocol.nostr.allow=always`, and
  `protocol.htree.allow=always` are configured (or our helper re-invokes
  `git fetch` with an explicit allowlist like `git-nostr` does). Our
  `cipfs git init` / `git-remote-ipfs` setup must write those `git config`
  entries automatically and never pass unvetted announcement URLs to a
  privileged transport without an allowlist check (SSRF guard).
- **`gitworkshop.dev`:** pure browser NIP-34 + GRASP client (repo browsing,
  issues, PRs, code review, CI status from Nostr events). Its weakness is
  that browsing/clone still depends on reachable GRASP Git servers and
  Nostr relays; content is not content-addressed end to end.

## 8. Cross-forge feature comparison

| Capability | GitHub | Radicle (Heartwood 1.10.3) | ngit + gitworkshop.dev (NIP-34 + GRASP) | Iris Git (Hashtree) | **c-ipfs (target)** |
| --- | --- | --- | --- | --- | --- |
| Identity | GitHub account / SSH / PAT | Ed25519 NID (`did:key`) + threshold delegates | Nostr secp256k1 (`npub`, NIP-46 bunker) | Nostr secp256k1 (`npub`) | libp2p PeerID + Nostr `npub` + NIP-46 |
| Repo naming | `owner/repo` (mutable, platform-owned) | `rad:<base58>` self-hashed JSON at `refs/rad/id` | `nostr://<npub>/<id>` (kind 30617) | `htree://<npub>/<name>` → mutable Nostr root CID | `ipfs://<CID>` / `ipns://<key>` + `nostr://` + `htree://` |
| Code storage | Central Git servers | Local bare Git + namespace refs (`refs/namespaces/<nid>`) | Bare Git on GRASP server(s) | Merkle chunk tree (CHK) on Blossom | UnixFS DAG + CAR + Bitswap + GRASP + Fractal XOR repair |
| Wire transport | HTTPS / SSH | Bespoke Noise XK gossip + multiplexed Git | HTTPS Git + Nostr WSS relays | HTTPS Blossom + Nostr WSS relays | libp2p Noise + Yamux/QUIC/WSS + Bitswap + Nostr WSS |
| Offline / local-first | Poor (needs github.com) | Strong (local node + seeds) | Partial (local git; PRs need relays/GRASP) | Partial (local `htree` daemon optional) | Strong (embedded node + LMDB outbox + CAR import/export) |
| Private repos | Mature RBAC / org teams | Encrypted private repos (Sept 2026 cleartext disclosure — verify fix status) | Relay/GRASP policy; no standard E2E private git | Public / link-visible (`#k=`) / author-only (NIP-44) | Link-visible + NIP-44/NIP-59 + capability-scoped CAR keys |
| Issues / PRs / review | Native, closed API | COB Git-DAG CRDTs (`xyz.radicle.issue/patch`) | NIP-34 kinds 1617–1619, 1621–1624, 1630–1633 | Nostr collaboration events in Iris Git | NIP-34 + git notes + `PLAN_GIT_NOTES_CHAT` |
| Signed releases | Tag signatures + Actions attestations | Signed `refs/rad/sigrefs` + `ngit`-style update | Signed 30618 + verified release assets (`ngit update`) | Nostr root CID + `release.json` manifest | Signed tags + cosign + Developer ID notarization + Nostr 1064 + CID/SHA-256 |
| Browser client | github.com (centralized) | Local `radicle-httpd` / Desktop | gitworkshop.dev (static JS over GRASP) | git.iris.to (static JS over Blossom/Nostr) | **C→WASM node in browser (gh-pages + offline PWA)** |
| Content-addressed code | No | Partial (Git SHA-1 + RID) | No (Git SHA-1 on GRASP) | Yes (Hashtree CID + CHK) | Yes (CIDv1 + CAR + Blossom + Fractal manifests) |
| Network resilience | Single provider | Seed nodes (`iris`/`rosa.radicle.network`) | Multi-relay + multi-GRASP (manual config) | Multi-Blossom + multi-relay | Multi-relay outbox + Bitswap DHT + Fractal repair + IPNS |
| Maturity / risk | Production standard | Bespoke wire; 2 protocol CVEs in 2026 | NIP-34 stable; GRASP server-dependent | Draft spec; small operator set | Core transport + DHT gates green (native `/tls/1.0.0`, K-buckets, 238 C tests, Kubo 0.43.0 + Helia interop); GRASP + WASM forge browser not started |

## 9. Why our C→WASM stack can do better than ngit, gitworkshop, and Iris Git

All three browser/CLI tools above still rely on **someone else's server**
for the actual Git bytes: gitworkshop needs a GRASP host; Iris Git needs
Blossom HTTP servers; ngit needs GRASP/HTTPS remotes; Radicle needs its
bespoke Noise XK seeds. Our differentiator is that **the browser itself can
run the content-addressed node**:

1. **In-browser C→WASM data plane (`wasm/`):** we already compile our
   CIDv1 / multihash / varint / DAG-CBOR / CAR codec to WASM
   (`docs/PLAN_CRAWL_WASM.md`). Extend that module with UnixFS DAG
   traversal, Git loose/pack object decoding, and Fractal XOR repair so the
   browser fetches **only the blocks it needs** (sparse tree/file browsing)
   directly from IPFS gateways, Bitswap-over-WebRTC/WebTransport bridges, or
   Blossom — verified by CID hash in WASM, never trusting the gateway.
2. **In-browser Nostr + indexer:** the same WASM build already powers our
   crawler/ASMap; running NIP-01 REQ + Schnorr verification in WASM lets the
   static gh-pages forge resolve `nostr://`, `ipns://`, and `htree://`
   client-side with zero backend.
3. **Push from CLI → instant global replication:** `cipfs git push`
   (or GRASP receive) writes a CAR snapshot, pins it across our MM/MR fleet,
   applies Fractal parity so a client missing chunks can repair locally,
   and publishes NIP-34 kinds 30617/30618 + kind 1064. Any browser opening
   the repo verifies the maintainer signature and reads content-addressed
   blocks immediately — even if the original GRASP host goes offline.
4. **Verifiable releases in the browser:** a visitor can fetch a release
   tarball over HTTP/IPFS, check its SHA-256 + cosign/Schnorr signature in
   WASM, and verify the Nostr announcement before downloading — something
   neither GitHub's UI nor gitworkshop/Iris Git does end to end today.

## 10. Sending Nostr events / DMs when networks (and GitHub) are flaky

Observed failure modes in our own runs: `relay.damus.io` returning
Cloudflare `503`, `relay.nostr.info` rejecting fresh keys, relays silently
dropping valid kind-4 events without an `OK` frame, and CI steps exiting 0
with `published_to: 0` ("Warning: nostr test report was not accepted by any
relay"). GitHub outages should never stall our agent/ops comms.

**Design: durable store-and-forward Nostr outbox (`nostr/outbox.c`)**
1. **Local-first queue:** `ipfs nostr publish`, `dm send`, and
   `scripts/nostr_test_report.sh` sign the event once and persist it in LMDB
   (`outbox/<event_id>` with target relay set, attempt count, next-attempt
   deadline) *before* attempting network I/O. The CLI returns the event ID
   immediately; `--wait` blocks until ≥K relays confirm.
2. **Multi-relay fan-out + jittered backoff:** try the healthy relay set
   (from our crawler catalog + `--healthy-set N`) concurrently with
   per-relay timeouts (3–5s connect, 5s `OK` wait) and exponential backoff
   with full jitter (1s → 2s → 4s … capped at 5m). Track per-relay state:
   `accepted`, `rejected:<msg>`, `timeout`, `shadow-suspect`.
3. **Readback verification (anti-shadow-drop):** after an `OK true`, issue a
   `REQ` for the event ID from a *different* relay (or our own `syd1` relay);
   if no relay serves it within the window, keep it queued for alternate
   relays instead of counting it as delivered.
4. **Background drain + NIP-77 reconciliation:** the daemon (and `syd1`)
   drains the outbox whenever connectivity returns and runs NIP-77
   negentropy sync between fleet relays (`syd1` ↔ BPro ↔ M1) so missed DMs
   and CI reports converge without manual re-sends.
5. **Off-Nostr fallback path:** if all Nostr WSS endpoints are unreachable
   (or port 443 is filtered), encapsulate the signed Nostr event in a CAR
   block and announce its CID over **IPFS pubsub / gossipsub** (or drop it
   into a watched repo directory via `ipfswatch`); any peer with Nostr
   access re-publishes it verbatim (signatures remain valid).
6. **Honest CI exit codes:** `nostr_test_report.sh --publish` and
   `nostr-ci-event` must fail (or enqueue durably and report `queued=1`)
   rather than silently passing with `published_to: 0`.

**Gate:** `test/scripts/test_nostr_flaky_outbox.sh` uses `tc netem` / a
toxiproxy-style local WS proxy to drop 50% of connections, delay `OK` frames
by 8s, and return 503 on the primary relay; asserts zero event loss, eventual
readback from a secondary relay, and DM decryption on M1.

## 11. Gap-filling roadmap & time-to-completion (protocol stability FIRST)

Directive (designer, 2026-12-12): **protocol stability outranks every forge
feature.** No forge phase below starts until Gate 0 is green and tagged.
Estimates are focused engineering days (1 day ≈ 1 long agent/human session
with build + unit + interop verification), assuming no new third-party deps
and differential oracles (`ngit`, `mmalmi/hashtree`, Kubo `0.43.0`) available
locally. Each phase lands in small, independently revertable commits behind
its own gate.

### Already done (do not re-estimate)

- Transport: Noise XX, Yamux v2 (flow control, keepalive, GO_AWAY, read
  deadline, FIN/`reader_stop` EOF), QUIC, WS/WSS, **native bidirectional
  `/tls/1.0.0`** (#33, Kubo `0.43.0` interop green).
- Routing/exchange: Bitswap 1.0/1.1/1.2 (HAVE/BLOCK/DONT_HAVE), Kademlia
  stranger fetch + **K-bucket routing table** + **48h provider TTL** +
  **no process-global lookup lock**, IPNS v2 over DHT.
- Content: UnixFS CIDv1 parity, DAG-CBOR, CAR v1 import/export, **Fractal
  XOR repair** (cross-arch MM verified), Blossom BUD-01/02/04/06.
- Git transport: `git-remote-ipfs` / `git-remote-ipns` in C and Rust
  (`git_remote_engine.rs`), MM-tested; signed/notarized releases + Nostr
  kind 1064 announcements; NIP-04/44/59 DMs.
- CI: dependency-cache prefix fix (~2× faster `build-c-ipfs`), opt-in
  self-hosted M1 + Intel macOS runners, dynamic free-port interop scripts.

### Gate 0 — Protocol stability baseline (HARD BLOCKER) — **2–3 days**

| Item | Gap closed | Verification gate | Est. |
| --- | --- | --- | --- |
| Cut `v0.6.6` + `syd1` convergence | Ships DHT hang fix, provider TTL, K-buckets, native `/tls/1.0.0`, yamux EOF fix to the public relay/gateway | Release `490…` all 11 jobs green; crates.io `0.6.6`; `syd1` `deploy.sh` converges + relay readback green | 0.25 d |
| `lsquic` shutdown teardown hardening | Clean daemon/FFI exit with live QUIC sessions (no use-after-free / hang in `lsquic_engine_destroy`) | `test_ffi_*` + daemon start/stop loop under QUIC traffic ×100, ASan/UBSan clean | 0.5–1 d |
| Serial `api_kubo_rpc` head-of-line blocking | Slow `cat` (missing CID, 60s) / `swarm/connect` on `5011` stalls `/api/v0/id` and health checks | Slow-verb concurrency test: `/api/v0/id` p99 < 200ms while a 30s `cat` is in flight | 0.5 d |
| DHT pipelined `alpha=10` + IP-group diversity + `/ipfs/lan/kad/1.0.0` serving | Round-parallel `alpha=3` → pipelined `alpha=10`; Amino `MaxPeersPerIPGroup=3`/`PerCpl=2`; serve LAN kad for loopback/private Kubo auto-mode peers | `test_dht_chain.sh` + `test_kubo_ipns_dht.sh` against Kubo auto-mode (no `dhtserver` pin) + lookup wall-clock bench | 1 d |
| Full MM/MR + Nostr comms soak on `v0.6.6` | Cross-arch + cross-region regression sweep before building forge state on top | BPro + M1 (Rosetta) + Intel + 3-region fleet: comms, fractal, git-remote, watch-topic, TLS dial all green | 0.5 d |

### Forge phases (strictly sequential after Gate 0; F1/F3a may parallelize)

| Phase | Gap filled (vs §8 matrix) | Deliverables & gate | Est. |
| --- | --- | --- | --- |
| **F1. Durable Nostr outbox (§10)** | "Multi-relay outbox" resilience; honest CI publish | `nostr/outbox.c` LMDB store-and-forward, multi-relay fan-out + jittered backoff, second-relay readback (anti-shadow-drop), daemon drain + NIP-77 fleet sync, IPFS pubsub/CAR fallback, non-zero/`queued=1` CI exit. Gate: `test_nostr_flaky_outbox.sh` (50% drops, 503 primary, 8s delayed `OK`) + M1 DM decrypt | **1–1.5 d** |
| **F2. GRASP server + unified `nostr://` helper (§5 G1/G2, §7)** | GRASP storage/transport; `nostr://` resolution; gitworkshop/ngit clone+push interop | G1: `info/refs` + `git-upload-pack` on relay HTTP port from `<repo>/git/<npub>/<name>.git`. G2: NIP-98 kind 27235 auth + kind 30617 maintainer check on `git-receive-pack`, pre/post-push 30618 tolerance, post-receive CAR + Fractal parity + fleet pin + 30618/1064 publish. `cipfs git init` writes `protocol.{ipfs,nostr,htree}.allow=always` + SSRF guard. Gate: `ngit` push → c-ipfs GRASP → `git clone nostr://…` via `git-remote-ipfs` + gateway clone, MM across M1/Intel | **2–3 d** |
| **F3a. Release mirror to `git.iris.to` (§6a Track 1)** | Tagged-release publishing to Iris Git / Blossom | `scripts/publish_release_iris.sh` (`git-remote-htree` push of signed tag + Blossom BUD-02 `releases/c-ipfs/<tag>/` + `release.json` + kind 1064 / NIP-33 event, verified from a clean `htree` profile). Gate: independent fetch + SHA-256 match on BPro + M1 | **0.5 d** |
| **F3b. Clean-room C `htree://` (§6a Track 2)** | Native `htree://` without Rust `git-remote-htree` | `nostr/htree.c` Merkle chunk tree + CHK modes (unencrypted, public, link-visible `#k=`, private NIP-44) over `core/blossom.c` + C `git-remote-htree` shim + `cipfs git`. Gate: golden vectors + differential chunk/encrypt/decrypt against `mmalmi/hashtree` + MM clone/push | **2–3 d** |
| **F3c. Radicle `rad-import` bridge (§5 R1)** | `rad://` read/import without bespoke Noise XK wire | Verify local `<storage>/<rid>` `refs/rad/id` SHA-1 → `rad:<base58>` + `refs/rad/sigrefs`, export canonical + namespace refs to CAR, publish 30617/1064. Gate: local Radicle RID → CAR → Kubo `dag import` / `cat` | **0.5–1 d** |
| **F4. NIP-34 issues / PRs / review + signed git notes (§8 collab row)** | Issues, PRs, code review, `PLAN_GIT_NOTES_CHAT` | `ipfs git issue` / `ipfs git pr` verbs (kinds 1617–1619, 1621–1624, 1630–1633) + signed git notes anchored as CIDs + NIP-77 sync; optional NIP-46 bunker signing (`PLAN_KEYS.md`). Gate: cross-machine issue/PR lifecycle BPro ↔ M1 ↔ `syd1` readable by `ngit` | **2 d** (+0.5–1 d if NIP-46 included) |
| **F5. C→WASM sparse forge browser + verifiable releases (§9; detailed UI plan in `docs/PLAN_WEB_UI.md`)** | Browser client that needs no GRASP/Blossom host trust | `web/forge/` based on `ipfs-gh-pages` Primer 11-tab UI behind the `__ipfsState`/`__ipfsCmd` bridge contract (NOT an `ipfs-webui` fork); `cipfs-forge.wasm` with UnixFS DAG walk, Git loose/pack/delta decode, Fractal repair, NIP-01 REQ + Schnorr verify; `/ipfs-gh-pages/git/1` + GRASP clone; static gh-pages SPA resolving `nostr://`/`ipns://`/`htree://` client-side; in-browser SHA-256 + signature check; offline PWA. Gate: CDP headless-Chrome suite on gh-pages (sparse clone + release verify + offline reload) | **3–4 d** (W4–W5; W1–W3 UI shell + native backend + Git clone: +4–5.5 d) |
| **F6. Private repos + capability-scoped CAR keys (§8 private row)** | Link-visible + author-only private Git repos | Encrypted CAR/UnixFS snapshots (link-visible `#k=` + NIP-44 author-only), Blossom NIP-98 auth, key rotation/revocation notes. Gate: unauthorized peer cannot read blocks; authorized link clone green MM | **1.5–2 d** |

### Total time-to-completion

- **Protocol stability baseline (Gate 0):** **2–3 focused days** — ships as
  `v0.6.6` + hardening.
- **Usable decentralized forge (Gate 0 + F1 + F2 + F3a):** **+4–5.5 days**
  (**~6.5–8.5 focused days total**). At this point `c-ipfs` matches
  gitworkshop/ngit + Iris Git release publishing, with content-addressed
  CAR snapshots and fleet replication.
- **Full parity across all four forges (Gate 0 + F1–F5):** **+9.5–13.5 days**
  (**~12–16 focused days total** ≈ 2.5–3.5 calendar weeks sequential, or
  ~2 weeks with F3b/F4/F5 parallelized after F2).
- **With private repos (F6):** **~14–18 focused days total.**

### Risk register (what could stretch estimates)

1. **Hashtree draft spec churn (F3b):** chunking/CHK details are only
   specified by `mmalmi/hashtree` code; mitigate by pinning a commit hash as
   the differential oracle before writing C.
2. **GRASP pre/post-push 30618 ordering (F2):** different `ngit`/GRASP
   versions disagree on whether 30618 precedes push; our receiver must
   validate the ref transaction directly against 30617 + NIP-98 rather than
   trusting a client-supplied 30618.
3. **WASM packfile memory (F5):** large Git packfiles in browser WASM need
   streaming delta resolution against gateway range requests rather than
   whole-pack buffering; cap initial browser support at repos ≤ 100 MiB.
4. **Radicle wire drift (F3c):** we deliberately do not implement Noise XK
   gossip; `rad-import` only reads local Radicle storage, so Radicle wire
   changes cannot break it.
