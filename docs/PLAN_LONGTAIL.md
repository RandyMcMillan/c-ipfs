# Long-tail implementation plan (#28, #30, #20, #19, #33, #29)

Ordered by value-per-effort. Each item lists design, files, steps, the gate
that proves it, and a rough size. Estimates assume the current v2-stack
patterns (dial_cached, dispatch adapter, DBG_SCOPE, script+CI gating).

---

## 1. CAR import/export — #28 — DONE 2026-12-02

Shipped as designed below (car/ module, CLI, unit + kubo cross-test in CI).
Kept for the record; see PROTOCOL_GAPS #28 for the as-built notes.

**Why first:** the gh-pages deploy already publishes `repo.car`; ingesting it
gives c-ipfs a fast offline import path, a kubo-interchangeable format
(`kubo dag export` / `ipfs dag import`), and a better `public-fetch` story
(fetch the CAR once over HTTP instead of racing provider variance).

**Design:** CAR v1 only. Header = varint-len + DAG-CBOR `{roots:[CID],version:1}`;
then varint-len-framed sections, each = CID bytes + block bytes. All the
primitives exist: varint (c-protobuf), CID decode (cid/), blockstore put
(blocks/). Export walks the DAG from a root (blockstore get + dag-pb link
traversal, exporter.c already does this shape).

**Files:** new `car/` module (`car_import.c`, `car_export.c`,
`include/ipfs/car/car.h`); CLI routes in `main/main.c` (`dag import <file>`,
`dag export <cid> > file.car`); Makefile wiring (car.o + explicit link lists
in main/Makefile and test/Makefile — the usual trap).

**Steps:**
1. `ipfs_car_import(node, fd)`: parse header (reject version != 1, log
   roots), stream sections, `ipfs_blockstore_put` each block (CIDv1 prefix
   handling per the dag-cbor work), return roots.
2. `ipfs_car_export(node, root_cid, fd)`: DFS from root over dag-pb links +
   raw leaves; write header + sections; dedupe visited CIDs.
3. CLI: `ipfs dag import file.car`, `ipfs dag export <cid>`.
4. Gates: round-trip unit test (add files -> export -> wipe repo -> import ->
   cat byte-exact); kubo cross-test (`kubo dag export` -> c-ipfs import ->
   cat; c-ipfs export -> `kubo dag import` -> kubo cat) as
   `test/scripts/test_kubo_car.sh`, wired into the kubo-relay-interop CI job.
5. Bonus: `test_public_fetch.sh` fast path — fetch `repo.car` over HTTPS,
   import, verify manifest CIDs locally (turns #8a CI green via a second,
   honest route; keep the bitswap path as its own job).

**Risk:** CAR v2 (pragma + index) — reject politely; kubo defaults to v1.

---

## 2. mDNS LAN discovery — #30 — DONE 2026-12-02

Shipped in c-libp2p v2 (src/net/mdns.c) + core/mdns_discovery.c; speaks the
modern `_p2p._udp.local` dnsaddr format and the legacy `_ipfs-discovery._udp`
form. Gate: test/scripts/test_mdns.sh (c-ipfs<->c-ipfs + kubo). Kept for the
record.

**Why:** zero-config LAN: the nat-test triangle and two-machine demos stop
needing explicit multiaddrs; kubo nodes on the LAN appear automatically.

**Design:** standard `_ipfs-discovery._udp.local` multicast (224.0.0.251:5353,
DNS-SD PTR queries; answers carry SRV/A → peer multiaddr + peer id in the
instance name per the libp2p mdns spec). c-libp2p has a legacy `net/mdns.c`
— check it first; likely needs the query/response parse modernized and a v2
glue that feeds discovered peers into the peerstore (NOT auto-connect:
kubo's default is discover+connect; make connect opt-in via config
`Discovery.MDNS.Enabled`, default off to keep tests deterministic).

**Files:** c-libp2p `net/mdns.c` (revive) or new `c-libp2p/v2/src/net/mdns.c`
(cleaner: v2 style, one thread: join multicast, respond to queries with our
records, parse answers → callback); `core/daemon.c` starts it when enabled;
peerstore add + optional `ipfs_v2_dial_cached`.

**Steps:**
1. Responder: answer PTR queries for `_ipfs-discovery._udp.local` with our
   peer id + listen addrs (DNS message build — keep a minimal encoder;
   no full DNS lib).
2. Querier: periodic PTR query (60s + on start); parse answers →
   `{peer_id, addrs}`.
3. Config gate + daemon wiring + identify of discovered peers.
4. Gate: `test_mdns.sh` — two c-ipfs daemons with MDNS on, no bootstrap,
   assert they connect within N seconds (CI-safe: multicast on loopback
   needs `IP_MULTICAST_LOOP`; kubo interop variant asserts kubo sees us via
   `ipfs swarm peers`).

**Risk:** CI multicast availability (GitHub runners allow loopback
multicast; gate the CI variant, keep the unit-level encode/parse tests
unconditional).

---

## 3. Fuzzing wired into CI — #20 (P2, ~1 session + ongoing triage)

**Why:** seven harness stubs exist unexercised; the public-network work
proved real peers send hostile-shaped data (oversized ids, malformed
frames — every crash this week was fuzzable input).

**Design:** clang libFuzzer (`-fsanitize=fuzzer,address`) targets built from
the existing `fuzz/fuzz_*.c` stubs; each links only the module it exercises
(cid, varint, protobuf, multibase, multistream parser, HTTP head parser).
Seed corpora from test fixtures + kubo-generated vectors. CI job runs each
target for a fixed budget (e.g. `-max_total_time=120`) on PRs, longer
nightly via schedule.

**Files:** `fuzz/Makefile` (per-target rules, clang detection, corpus dirs
`fuzz/corpus/<target>/`), `.github/workflows/fuzz.yml` (new; ubuntu,
clang, `continue-on-error: false`), seed corpora committed.

**Steps:**
1. Make each stub a real `LLVMFuzzerTestOneInput` driving the parser with
   bounds checks asserted (no-ASAN violations = pass).
2. Corpus seeds: valid + truncated + boundary inputs per format (CIDv0/v1,
   varint edges 0x7f/0x80/overflow, multistream lines, HTTP heads).
3. Local runner: `make fuzz FUZZ_SECONDS=60`.
4. CI: matrix over targets; on crash, upload the artifact.
5. Triage loop: every crash becomes a regression unit test (the week's
   crash fixes — message_free chain-free, peer_id_to_string overflow,
   base58 pointer-write — would all have been caught here; add those
   inputs as seed/regression cases immediately).

**Risk:** harnesses that need module init (HTTP request parser pulls in
node deps) — keep targets to pure parsers first.

---

## 4. Resource manager — #19 (P2, ~1-2 sessions)

**Why:** a public-network daemon currently has no caps: every inbound conn
spawns threads (yamux reader + dispatch handlers), peerstore grows
unbounded, want queues unbounded. One hostile peer can exhaust fds/threads.

**Design:** three cheap, high-value limits first (kubo's rcmgr is far
richer; match the effect, not the API):
1. **Connection cap:** max inbound v2 sessions (config
   `Swarm.ResourceMgr.MaxConnections`, default 256). Enforce in the
   listener accept: count live sessions (registry exists), refuse+close
   beyond the cap.
2. **Stream caps:** max concurrent inbound streams per session (yamux:
   refuse new SYNs beyond N, default 64) and per-protocol handler threads
   (dispatch: bounded pool instead of thread-per-stream — the dispatch
   adapter already serializes; add a counting semaphore).
3. **Peerstore/wantlist bounds:** LRU-evict peerstore entries beyond N
   (never evict CONNECTED), cap wantlist entries per peer (bitswap
   already has maxOutstanding-ish knobs — verify + default them).

**Files:** `core/v2_listen.c` (conn cap), `c-libp2p/v2/src/conn/yamux.c`
(stream cap on the SYN path), `core/v2_dispatch.c` (handler semaphore),
`c-libp2p/peer/peerstore.c` (LRU), config parse in `repo/fsrepo/fs_repo.c`.

**Steps + gate:** `test_resource_caps.sh` — open cap+1 connections / streams
from a script, assert refusals and daemon stability (fd count steady);
unit tests for the LRU; CI variant in kubo-relay-interop job.

---

## 5. TLS 1.3 transport `/tls/1.0.0` — #33 — DONE 2026-12-12

Shipped as designed below: `c-libp2p/v2/src/conn/tls_stream.c` (BIO-pair
`Libp2pV2Stream` over BoringSSL TLS 1.3, ALPN `libp2p`, IANA OID
`1.3.6.1.4.1.53594.1.1`, single-cert check + SignedKey peer-ID verification),
wired into both `core/v2_listen.c` (inbound) and
`transport/swarm_dialer_v2_bridge.c` (outbound, `/tls/1.0.0` preferred with
`/noise` fallback on `na`). Gates: `test_tls_stream_v2_loopback` (mutual
Ed25519 auth, echo, wrong-peer rejection) and
`test/scripts/test_kubo_tls_stream.sh` (Kubo 0.43.0 inbound + outbound +
256 KiB Bitswap fetch over TLS + yamux, SHA-256 verified), wired into
`helia-interop.yml`. Kept for the record.

**Why:** go/js libp2p prefer TLS before noise; we answer `na` and fall back
(works everywhere today). Implementing it matches modern preference and
unlocks TLS-only peers. BoringSSL is already built in-tree for QUIC.

**Design (libp2p TLS spec):** multistream `/tls/1.0.0` then TLS 1.3 with a
self-signed cert carrying the libp2p pubkey extension
(OID 1.3.6.1.4.1.45121.1.5... — actually `.45121.1.13` per current spec;
VERIFY against go-libp2p at implementation time), handshake auth = cert
extension signature over the libp2p handshake key. BoringSSL provides the
TLS; we add: cert generation at daemon start (ECDSA P-256, extension
embedding the identity pubkey + sig), the verify callback extracting +
verifying the peer's extension, and a `Libp2pV2Stream` wrapper over the
SSL object (read/write/close like tcp.c/ws_dial.c).

**Files:** new `c-libp2p/v2/src/net/tls_transport.c`; negotiation added to
the dial (`swarm_dialer_v2_bridge.c`: propose /tls/1.0.0, fall back to
noise) and the listener (`v2_listen.c`: answer /tls/1.0.0).

**Steps + gate:** cert+extension build/verify unit tests (round-trip vs a
go-libp2p-generated cert fixture); interop script `test_kubo_tls.sh`
(kubo dials us with TLS chosen — force via its transport prefs or just
observe multistream picks tls; we dial kubo likewise); CI in the
kubo-relay-interop job.

**Risk:** BoringSSL API churn; the extension OID/format must match the
deployed spec exactly — pin to go-libp2p v0.49's pb.

---

## 6. WebTransport — #29 (P3, largest, ~3+ sessions)

**Why last:** browsers prefer it, but nothing in the current interop matrix
requires it; WS + wss now cover browser-reachable transports.

**Reality check:** lsquic DOES ship an HTTP/3 layer (its `http_*` API and
the `lsquic_http` helpers) — the earlier "no H3" note understates it, but
WebTransport still needs: H3 SETTINGS (H3_DATAGRAM, WT max sessions), the
CONNECT-with-:protocol=webtransport handshake, session streams
(0x41-prefixed), datagram flow, and the libp2p webtransport cert model
(short-lived self-signed + certhash multihash addrs — we already parse
/certhash/ in multiaddr).

**Design:** new `c-libp2p/v2/src/net/webtransport.c` beside quic_listen.c,
reusing the lsquic engine plumbing (engine_lock, verify-callback FIFO)
from the QUIC transport; browser-only initially (server role), since
libp2p-webtransport between native nodes is rare (they use QUIC).

**Steps + gate:** H3 SETTINGS + CONNECT handling unit-tested against
recorded browser handshakes; the helia harness's browser page
(`relay.js` in-page peer) dials our `/webtransport` listener — the
ultimate gate is the browser page connecting over WT instead of WS;
addr advertisement (`/quic-v1/webtransport/certhash/<h>`) in identify.

**Decision point:** revisit AFTER mDNS+CAR+fuzz land; if browser-over-WT
becomes a hard requirement sooner, pull it forward.

---

## Suggested sequencing

| Session | Item | Gate |
|---|---|---|
| 1 | #28 CAR | kubo cross-import/export green + public-fetch CAR fast path |
| 2 | #30 mDNS | zero-config two-daemon connect (CI-safe variant) |
| 3 | #20 fuzzing | CI job green, week's crash inputs as regression corpus |
| 4 | #19 resource caps | cap-refusal script + fd-stability under load |
| 5 | #33 TLS transport | kubo TLS-chosen handshake both directions |
| 6 | #29 WebTransport | browser page connects over WT |

Each lands independently committable with its own gate, per repo discipline.

---

## 7. WebAssembly — c-ipfs/c-libp2p wasm (P3, phased, per wasm/README.md)

**Goal (from `wasm/README.md`):** c-ipfs/c-libp2p compiled to WebAssembly,
with two interop tracks — helia (browser/JS) and kubo (native).

**Phase A — codec kit (~1 session, no networking):** compile the pure
parsers/codecs to wasm32 with Emscripten: cid (v0/v1), multihash,
multibase, varint, dag-pb, dag-cbor, unixfs reassembly, and the #28 CAR
reader. These are allocation-clean C with no sockets/threads — an
`EMSCRIPTEN_BINDINGS`-style or plain exported-C surface
(`cipfs_cid_decode`, `cipfs_dag_pb_links`, ...) plus a thin JS wrapper
(`wasm/cipfs-codec.mjs`).
- **Helia interop gate:** a JS test (`helia/wasm-codec-test.mjs`) that
  cross-checks wasm outputs against `@multiformats/cid`,
  `@ipld/dag-cbor`, `@helia/unixfs` over shared fixtures (the repo
  manifest CIDs + kubo-generated blocks). Runs in CI beside the compat
  suite.
- Files: `wasm/Makefile` (emcc rules), `wasm/exports.c`,
  `wasm/cipfs-codec.mjs`, `helia/wasm-codec-test.mjs`.

**Phase B — node under WASI (~2-3 sessions):** the full v2 stack under
wasmtime with `wasi:sockets` (real TCP): daemon-lite that can dial,
noise+yamux, bitswap-fetch, and serve the gateway over stdout/HTTP.
Blockers to plan for: (1) the blocking-read threading model — wasi
pthreads exist but preview2 socket semantics differ; budget a
single-threaded poll-based variant of the v2 dial path OR wasi-threads
with wasmtime flags; (2) TLS/crypto: build the vendored mbedtls (pure C)
rather than OpenSSL/BoringSSL for the wasm target; (3) lws/lsquic are
out (ws via raw wasi sockets + a minimal ws client, no QUIC).
- **Kubo interop gate:** `wasmtime run cipfs.wasm -- swarm connect
  <kubo>` + `cat <cid>` from a local kubo, scripted as
  `test/scripts/test_wasm_kubo.sh`.
- Files: `wasm/wasi/` build glue, poll-variant transport shim.

**Phase C — browser full node (decision point, large):** emscripten
build with wss-only transport (browser constraint), single-threaded
event loop, helia-style identify/dcutr interplay. Only worth it once
Phase A proves the toolchain and Phase B proves the poll-based stack;
revisit after #29 WebTransport (a browser WT listener would pair with
this).

**Sequencing:** Phase A slots after #28 CAR (the CAR reader is the
killer codec-kit demo — browser-side repo.car inspection). Phases B/C
stay behind the native long tail unless a browser-node requirement
lands sooner.

---

## 8. `ipfs config` verb (kubo parity) — planned 2026-12-06

Kubo's `ipfs config <dotted.key> [value]` / `--json` / `--exists` over the
raw repo config JSON. Discovered missing when test setup had to edit
config files by hand (no CLI path to set Addresses.API/Swarm for an
isolated test daemon).

Design: operate on the raw config JSON file (NOT the typed RepoConfig
struct — kubo semantics are arbitrary dotted paths incl. keys our struct
doesn't model). Requires a small JSON DOM: vendor cJSON (single-file
MIT) into thirdparty/ rather than hand-rolling a parser that can corrupt
user configs. Verbs: get (strings unquoted; `--json` for raw),
set (string by default, `--json` parses the value), `--exists`.
Daemon behavior unchanged (config read at start; kubo same). Gate:
round-trip set/get on a scratch IPFS_PATH incl. nested
(`Addresses.API`), array index (`Bootstrap.0`), `--json` object set,
and a corrupted-file refusal. Estimate: half a session once cJSON is in.
