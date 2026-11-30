# Protocol Compliance Analysis — c-ipfs vs Kubo v0.43.1

**Date:** 2026-10-17  
**Revised:** 2026-11-27 (code-derived re-assessment; see "Revision notes" below)  
**c-ipfs baseline:** `master @ 6c81341` (working tree has uncommitted `core/api.c` gateway fix + `test/Makefile`)  
**Kubo baseline:** `/Users/Shared/github/kubo @ v0.43.1` (`acc53c093`)  
**Target profile:** `ipfs-compatibility-profile.json` (declares Kubo v0.43.0; Kubo has since shipped v0.43.1 with minor fixes)  
**Scope:** libp2p, IPLD/multiformats, UnixFS, repository, routing/bitswap, naming, daemon/HTTP API/CLI/gateway.

This report is a static + evidence-based audit. It does not re-run the full Kubo interop harness; the harness (`test/scripts/test_kubo_interop.sh`) currently stops at the Noise/multistream swarm-connect step, which is the primary P0 blocker.

## Revision notes (2026-11-27)

The 2026-11-27 revision re-derived every protocol claim below from source code
(protocol IDs, handler registrations, wire codecs) rather than from the prior
reports or compatibility docs. Headline deltas from the 2026-10-17 assessment:

- **The v2 listener is live but serves only Identify.** The daemon accept loop
  (`core/null.c:288`) runs the v2 stack (multistream → `/noise` → Noise XX →
  yamux) and dispatches inbound streams to `/ipfs/id/1.0.0` only
  (`core/v2_listen.c:112-118`). The v1 swarm protocol-handler vector — which
  contains the inbound Kademlia and Bitswap handlers — is still built
  (`core/ipfs_node.c:42-107`) but is no longer reachable from the accept loop
  (the v1 connection path in `core/null.c:290-299` is commented out). Inbound
  DHT/bitswap are therefore dead at runtime even though the handlers exist.
- **QUIC is wired, not scaffold.** `/udp/…/quic-v1` listen (per configured swarm
  addr, behind `HAS_LSQUIC`) and dial paths are compiled into the daemon
  (`core/null.c:156-224`, `c-libp2p/v2/src/net/quic_listen.c`,
  `c-libp2p/v2/src/net/quic_dial.c`). WebSocket gained a dial fallback
  (`core/http_request.c:498`) but still has no listener.
- **No `/ipfs/ping/1.0.0`.** `ipfs ping` sends a DHT `MESSAGE_TYPE_PING`
  instead (`routing/online.c:470-504`), which Kubo DHT-client peers do not
  answer.
- **libp2p TLS 1.3 exists for QUIC** (`c-libp2p/v2/src/conn/tls.c`) but is not
  offered over TCP (TCP is Noise-only).
- **Gossipsub was found to be wire-broken where the old report said only
  "scaffold":** the GRAFT/PRUNE encoders use ControlMessage field numbers 4/5;
  the spec uses graft=3, prune=4 (`pubsub/gossipsub.c:70,101`). The topic
  string is `/meshsub/1.0.0`; Kubo speaks `/meshsub/1.1.0`. No handler is
  registered anywhere; only unit tests reference the encoders.
- Newly recorded wire defects: AutoNAT DialResponse length field is a single
  byte (overflows >255-byte bodies, `c-libp2p/autonat/autonat.c:51-62`); IPNS
  records are always published with sequence=1 (`namesys/publisher.c:243-248`);
  DHT provide advertises `/ip4/127.0.0.1/tcp/…` as the provider address
  (`routing/online.c:408`).

## 1. Executive summary

| Area | Status | Notes |
|---|---|---|
| Multiformats (CID/multihash/multibase) | Partial | CIDv0/v1, multihash, multibase compile and have unit tests; identity multihash and canonical varint need Kubo interop confirmation. |
| IPLD codecs | Partial | `raw` and `dag-pb` implemented; `dag-cbor` is link-tag-only (no general encoder/decoder). Selectors not implemented. |
| UnixFS v1 | Partial | Files/dirs/symlinks, HAMT, chunking implemented; balanced/trickle layouts and mtime/mode metadata partly handled; no Kubo interop tests. |
| Repository (blockstore/datastore/pins/GC) | Partial | FlatFS + LMDB, sharded blockstore, pins, repo lock, GC; filestore/provider reannouncement unverified. |
| libp2p (TCP/multistream/Noise/Yamux/Identify) | Partial | Noise XX works inbound + outbound; Identify live in daemon (TCP and QUIC listeners); inbound serves Identify only — bitswap/kad handlers orphaned (see §3.5.4). |
| QUIC / WebSocket transports | Partial | QUIC-v1 dial+listen wired behind `HAS_LSQUIC` (interop unverified); WS dial fallback exists, no WS listener; WebTransport/WebRTC-direct absent. |
| NAT traversal (relay v2 / AutoNAT / DCUtR / hole punching) | Not started | Config flags + relay-hint vectors and AutoNAT protobuf encoders only; no protocol handlers. |
| mDNS LAN discovery | Partial | Service wired (`c-libp2p/discovery/discovery.c:158-164`); end-to-end verification pending. |
| Kademlia DHT | Partial | All 6 kad message types have client+server handlers, but inbound handlers are unreachable at runtime; iterative lookup capped at 2 rounds; provide goes to all connected peers and advertises 127.0.0.1. |
| Bitswap | Partial | Wire format complete; decision engine + want manager + peer request queue present; outbound fetch path works; inbound handler not dispatched at runtime (same wiring gap as DHT). |
| IPNS | Partial | V1 + partial V2 signing/verification; publish always uses sequence=1; pubsub distribution and recursive resolution incomplete. |
| DNSLink | Partial | Resolver + `_dnslink` fallback + `/ipns/<domain>` gateway path present; cache and robustness need work. |
| HTTP Gateway | Partial (good progress) | Range requests, CORS, directory listings, index.html, trustless `?format=raw`, DNSLink, HEAD/OPTIONS, Kubo extension headers. |
| HTTP API (/api/v0) | Partial | 19 top-level commands advertised (`core/http_request.c:1345`); most Kubo endpoint families missing (bitswap, dht, pubsub, files/MFS, refs, stats, cid, routing…). |
| CLI | Partial | 12 top-level verbs; Kubo exposes 30+. Many operations only via HTTP API or not at all. |
| GossipSub/PubSub | Scaffold — wire-broken | Encoders not registered as a protocol handler; GRAFT/PRUNE field numbers off-by-one vs spec; version string `/meshsub/1.0.0` vs Kubo's `/meshsub/1.1.0`. |
| Resource management | Not started | No connection/bandwidth limits. |
| Fuzzing/security hardening | Not started | No fuzz targets. |

**Bottom line:** c-ipfs is a credible partial implementation with strong UnixFS/gateway coverage, a working Noise/Identify path in both directions, and QUIC dial/listen code wired behind a build flag — but it is **not yet Kubo-interoperable end-to-end**: the live listener serves Identify only (inbound bitswap/kad handlers are orphaned), there is no `/ipfs/ping/1.0.0`, gossipsub is unregistered and wire-broken, and relay/AutoNAT/hole-punching are absent. Protocol-level gaps are now concentrated in inbound dispatch, reachability (ping/relay/AutoNAT/DCUtR), gossipsub correctness, Kademlia standard compliance, IPNS sequence handling, and API/CLI surface area.

## 2. Methodology

1. Compared `ipfs-compatibility-profile.json` / `ipfs-compatibility-matrix.json` feature list against source evidence.
2. Walked `c-libp2p/v2/` for protocol implementation status.
3. Diffed Kubo's `rootSubcommands` (`core/commands/root.go`) against c-ipfs CLI verbs (`main/main.c::parse_arguments`) and HTTP dispatch (`core/http_request.c::ipfs_core_http_request_process`).
4. Inspected `transport/{quic,ws}_transport.c`, `ipld/dag_cbor.c`, `namesys/*`, `exchange/bitswap/*`, `routing/*`, `core/api.c`.
5. Reviewed existing `PROTOCOL_GAPS.md`, `PROGRESS_UPDATE.md`, `RESUME_PLAN.md`.
6. **2026-11-27 revision:** re-derived the protocol inventory from source alone — protocol-ID string constants, protocol-handler registrations, daemon wiring (`core/null.c` accept loop, `core/v2_listen.c` dispatch, `core/ipfs_node.c` handler vector), and wire codec field numbers — without relying on any prior report or compatibility doc. Kubo-side claims use the Kubo v0.43/go-libp2p ≥0.42 protocol set as baseline. No new interop runs were performed.

## 3. Feature-by-feature compliance

### 3.1 Multiformats / CID

- **Evidence:** `cid/cid.c`, `multibase/multibase.c`, `c-libp2p/c-multihash`.
- **Status:** Partial.
- **Gaps:** Kubo interop vectors not executed; identity multihash round-trips; canonical unsigned-varint encoding needs verification against Kubo output. No fuzzing.
- **Kubo reference:** `core/commands/cid.go`, `core/commands/multibase.go`.

### 3.2 IPLD

- **Evidence:** `blocks/*`, `merkledag/*`.
- **Status:** Partial.
- **Implemented:** `raw`, `dag-pb` (link ordering, traversal, bounded export).
- **Missing:** full `dag-cbor` codec (only link tag-42 helper in `ipld/dag_cbor.c`); selectors; `dag put`/`dag get` parity for arbitrary CBOR.
- **Kubo reference:** `core/commands/dag.go`, `ipld/*`.

### 3.3 UnixFS v1

- **Evidence:** `unixfs/unixfs.c`, `unixfs/hamt.c`, `importer/*`, `exporter` (via `core/api.c`).
- **Status:** Partial.
- **Implemented:** files, directories, HAMT sharding, chunking, import/export, symlinks (partial).
- **Gaps:** balanced vs trickle layout selection; mode/mtime metadata; large-file performance; Kubo interop on chunk boundaries.

### 3.4 Repository

- **Evidence:** `repo/fsrepo/*`, `flatfs/*`, `blocks/blockstore*.c`, `pin/*`.
- **Status:** Partial.
- **Implemented:** FlatFS, LMDB, repo version 18 (matches Kubo), locking, pins, GC, sharded blockstore.
- **Gaps:** filestore, provider reannouncement, crash-safety stress tests, migration tooling.

### 3.5 libp2p

#### 3.5.1 Transports

| Transport | c-ipfs | Kubo v0.43 | Status |
|---|---|---|---|
| TCP | Yes — IPv4 listener, IPv4/IPv6 dial | Yes | Partial (no TCP listener on IPv6) |
| QUIC (quic-v1) | Dial + listen wired behind `HAS_LSQUIC` (`core/null.c:156-224`, `c-libp2p/v2/src/net/quic_{dial,listen}.c`) | Yes (quic-v1) | Partial — interop unverified |
| WebSocket | Dial-only fallback in swarm-connect (`core/http_request.c:498`); `ws_listen` exists but daemon never starts it | Yes (dial + listen) | Partial |
| WebTransport | No | Yes | Not implemented |
| WebRTC-direct | No | Yes (default-on since Kubo 0.30) | Not implemented |
| DNSADDR bootstrap | Recursive TXT resolver, materializes `/dns4` → `/ip4` (`transport/dnsaddr_resolver.c`, `repo/config/bootstrap_peers.c`) | Yes | Partial — needs end-to-end tests |
| Relay v2, AutoNAT, DCUtR | Config flags, relay-hint vectors, AutoNAT encoders only | Yes | Not started |
| mDNS | Wired (`c-libp2p/discovery/discovery.c:158-164`) | Yes | Partial — verification pending |

#### 3.5.2 Security

| Protocol | c-ipfs | Kubo v0.43 | Status |
|---|---|---|---|
| SECIO | Still built and registered (`core/ipfs_node.c:46`) but never negotiated (dialer skips it, `c-libp2p/conn/dialer.c:284`) | Removed (2020) | Dead weight — should be deleted |
| Noise XX | Inbound + outbound, `Noise_XX_25519_ChaChaPoly_SHA256` (`c-libp2p/v2/src/conn/noise.c:553,799`) | Required | Working (per interop test) |
| TLS 1.3 | libp2p-TLS over QUIC only (`c-libp2p/v2/src/conn/tls.c`, `core/null.c:173`) | Yes (QUIC and TCP) | Partial — not offered over TCP |

#### 3.5.3 Multiplexers

| Muxer | c-ipfs | Kubo v0.43 | Status |
|---|---|---|---|
| yamux | Real implementation: WINDOW_UPDATE+SYN on stream open, FIN, windowing (`c-libp2p/yamux/yamux.c:437-446,717`); v2 session in `c-libp2p/v2/src/conn/yamux.c` | Yes | Partial — PING/GO_AWAY unhandled |
| mplex | Scaffold registered (`core/ipfs_node.c:57-58`, `/mplex/6.7.0`) | Removed from go-libp2p | Dead weight — no peer to interoperate with |

#### 3.5.4 Multistream-select / Identify

- **Outbound chain:** `TCP → /multistream/1.0.0 → /noise → Noise → /multistream/1.0.0 → /yamux/1.0.0` works (per `PROTOCOL_GAPS.md`).
- **Inbound chain (live daemon):** same negotiation, then yamux stream dispatch — **Identify only** (`core/v2_listen.c:112-118`). All other inbound protocols get "No handler" and the stream is closed. The QUIC listener behaves identically (`core/v2_listen.c:215-219`).
- **Orphaned v1 handlers:** the v1 swarm vector still builds inbound handlers for secio, journal, kad, bitswap, multistream, yamux, mplex, identify (`core/ipfs_node.c:42-107`), but the daemon accept loop never dispatches to it (`core/null.c:288` vs commented-out block at `core/null.c:290-299`). Inbound kad/bitswap are dead code at runtime until re-wired.
- **Identify fields:** the daemon sends publicKey (1), listenAddrs (2), protocolVersion (5, `ipfs/0.1.0`), agentVersion (6, `c-ipfs/0.1.0`) — but never protocols (3) or observedAddr (4) (`c-libp2p/v2/src/identify/identify_v2.c:90-127`). Consequences: no observed-address NAT feedback; peers cannot discover our supported protocols via Identify.
- **No `/ipfs/id/push/1.0.0`.**

#### 3.5.5 Ping protocol (`/ipfs/ping/1.0.0`)

- **Status:** Not implemented. `ipfs ping` and the peer-maintenance loop send a DHT `MESSAGE_TYPE_PING` over an open kad stream instead (`routing/online.c:470-504`, `core/null.c:144-149`).
- **Interop impact:** Kubo's `ipfs ping` uses `/ipfs/ping/1.0.0`; Kubo DHT-client peers do not answer kad PING messages. Cross-implementation `ping` fails in both directions.

### 3.6 Routing (Kademlia DHT)

- **Evidence:** `routing/k_routing.c`, `routing/online.c`, `c-libp2p/routing/dht*.c`.
- **Status:** Partial.
- **Implemented:** all 6 kad/1.0.0 message types (PUT_VALUE, GET_VALUE, ADD_PROVIDER, GET_PROVIDERS, FIND_NODE, PING) with client and server handlers (`c-libp2p/routing/dht_protocol.c:494-513`); XOR-ordered candidate ranking with alpha=3 per round (`routing/online.c:49-68`).
- **Gaps:**
  - Iterative lookup terminates after 2 rounds regardless of remaining closeness (`routing/online.c:122,329`); Kubo iterates until no closer peers are returned.
  - `Provide` sends ADD_PROVIDER to **all** connected peers instead of the K closest to the key (`routing/online.c:439-456`).
  - The provider record advertises `/ip4/127.0.0.1/tcp/…` — unreachable to remote peers; Kubo uses observed addresses (`routing/online.c:404-412`).
  - Inbound kad handlers exist in the v1 vector but are **not reachable at runtime** (see §3.5.4); remote peers cannot query us.
  - Standard bucket splitting/maintenance, provider record expiration + re-provide, signed provider record validation.
- **Kubo reference:** `routing/`, `core/commands/dht.go`, `core/commands/routing.go`.

### 3.7 Bitswap

- **Evidence:** `exchange/bitswap/*`.
- **Status:** Partial.
- **Implemented:** full 1.2.0 wire format — wantlist entries (block/cancel/priority/wantType/sendDontHave), `full` flag, payload blocks with CID prefix, blockPresence (`exchange/bitswap/message.c`); decision engine, want manager, peer request queue, futures (`engine.c`, `want_manager.c`, `wantlist_queue.c`, `future.c`, `peer_request_queue.c`); outbound dial on `/ipfs/bitswap/1.2.0` (`exchange/bitswap/network.c:39`).
- **Gaps:**
  - Inbound bitswap handler is built into the v1 vector but **not dispatched at runtime** (see §3.5.4) — the node can fetch from Kubo peers but cannot serve them.
  - Session deduplication, retry policy, provider/DHT fallback unverified; multi-node tests disabled (timing).
- **Kubo reference:** `exchange/bitswap/`, `core/commands/bitswap.go`.

### 3.8 Naming (IPNS / DNSLink)

- **IPNS:** V1 + partial V2 (signing/verification, embedded pubkey, LMDB for large records). Publish path: stores locally, then sends PUT_VALUE to the 10 nearest peers (`namesys/publisher.c:384`). Known defects: sequence is always 1 and never persisted/incremented (`namesys/publisher.c:243-248`), so successive publishes do not supersede. Gaps: v2 protobuf `data` field completeness, EOL/validity enforcement, pubsub distribution, recursive resolution, cache policy.
- **DNSLink:** resolver with `_dnslink` fallback and gateway integration; recursive DNSADDR bootstrap partially implemented (`transport/dnsaddr_resolver.c`).
- **Kubo reference:** `namesys/*`, `core/commands/name.go`, `core/commands/resolve.go`, `dnslink/*`.

### 3.9 HTTP Gateway

- **Evidence:** `core/api.c` (gateway path).
- **Status:** Partial but advanced.
- **Implemented:** `/ipfs/<cid>`, `/ipns/<name>` (incl. DNSLink), directory listings, `index.html`, trailing-slash redirects, `?format=raw`, HEAD/OPTIONS, Range (206/416), CORS, Kubo extension headers (ETag, X-Ipfs-Path, X-Ipfs-Roots, X-Content-Type-Options, Cache-Control, Accept-Ranges).
- **Gaps:** content-type negotiation (Accept header), CAR/trustless streaming, IPNS gateway specifics, immutable cache semantics verification, large-file streaming (current code materializes whole content in memory).
- **Kubo reference:** `core/corehttp/gateway*.go`.

### 3.10 HTTP API (/api/v0)

Implemented endpoints (from `core/http_request.c`):
`name/*`, `object/*`, `dht`/`dht/findprovs`, `swarm/*`, `id`, `version`, `block/get`, `block/put`, `cat`, `get`, `add`, `dag/get`, `dag/put`, `ls`, `pin/add`, `pin/ls`, `repo/gc`.

Missing vs Kubo (root subcommands / RPC): `bitswap/*`, `block/stat/rm`, `bootstrap/*`, `cid/*`, `commands`, `config/*`, `dag/resolve`, `dht/get`, `dht/put`, `dht/findpeer`, `dht/query`, `diag/*`, `files/*`, `filestore/*`, `key/*`, `log/*`, `mount`, `name/pubsub/*`, `object/data/links/patch/new/put/stat`, `p2p/*`, `pin/rm/verify`, `provide/*`, `pubsub/*`, `refs/*`, `resolve`, `repo/*` (fsck, stat, version, gc already), `routing/*`, `stats/*`, `shutdown`, `swarm/addrs/*`, `swarm/peers`, `swarm/connect`, `swarm/disconnect` (connect may be CLI only), `update`, `version/deps`, `multibase/*`.

### 3.11 CLI

c-ipfs top-level verbs: `init`, `add`, `object get`, `cat`, `dns`, `daemon`, `ping`, `get`, `name`, `swarm`, `id`, `nostr`.  
Kubo exposes 30+ (see §2 of Kubo `--help`). Large surface gap; many commands have no CLI equivalent (config, repo, pin, block, dag, cid, multibase, bootstrap, dht, routing, bitswap, pubsub, p2p, files, filestore, provide, stats, diag, log, key, mount, refs, resolve, update, version, commands, shutdown).

### 3.12 PubSub / GossipSub

- **Status:** Scaffold — and wire-broken where implemented.
- `pubsub/gossipsub.c` (192 lines) contains only hand-rolled protobuf encoders/parsers for GRAFT and PRUNE. Nothing registers a `/meshsub/*` protocol handler; the only callers are unit tests (`test/testit.c:262-263`).
- **Wire defect:** the encoders put GRAFT at ControlMessage field 4 and PRUNE at field 5 (`pubsub/gossipsub.c:70,101`); the spec numbers them graft=3, prune=4 (ihave=1, iwant=2). Messages would be misread by any conforming peer even after wiring.
- **Version skew:** the topic string is `/meshsub/1.0.0` (GOSSIPSUB_ID_v1_1, `pubsub/gossipsub.c:6`); Kubo v0.43 speaks `/meshsub/1.1.0` (gossipsub v1.1 with peer exchange and scoring).
- **Kubo reference:** `core/commands/pubsub.go`, `p2p/pubsub/*`.

### 3.13 Resource management

- **Status:** Not started. No connection/bandwidth/protocol limits.

### 3.14 Fuzzing / security hardening

- **Status:** Not started. No fuzz targets; parser limits unverified.

### 3.15 FFI progress callbacks

- **Status:** Partial (`ipfs_ffi_unixfs_add_bytes_with_progress` reported). Chunked progress present.

## 4. Test evidence

- Test binary `test/test_ipfs` registers 204 tests; 45 disabled (multi-node timing / CI crashes).
- Disabled tests include bitswap multi-node retrieval, core API cat/name resolution, DHT interop-ish tests.
- Kubo interop script (`test/scripts/test_kubo_interop.sh`) validates: daemon startup, `swarm connect`, add→cat both directions, DAG-CBOR vectors. Currently blocked at swarm connect due to P0 libp2p gaps.
- Kubo RPC interop test exists: `test/routing/test_kubo_rpc_interop.c`.

## 5. Priority recommendations (next work)

1. **P0 (blocker):** Re-wire inbound protocol dispatch. The v2 listener must route non-Identify streams to the existing kad/bitswap handlers (move them out of the orphaned v1 vector, `core/v2_listen.c:112-118`, `core/ipfs_node.c:42-107`). Without this the node cannot serve content or answer DHT queries, no matter how complete those handlers are.
2. **P0:** Add `/ipfs/ping/1.0.0` so `ipfs ping` interoperates with Kubo (today it sends DHT PING, `routing/online.c:470-504`).
3. **P0:** Fix the gossipsub wire bugs (field numbering, `/meshsub/1.1.0` string) before any pubsub wiring work, or the mesh will misbehave against Kubo.
4. **P1:** Verify QUIC dial/listen against Kubo behind `HAS_LSQUIC`; then WS listener wiring (dial fallback already exists).
5. **P1:** Kademlia standard compliance: unround-capped iterative lookup, provide-to-closest, observed (not 127.0.0.1) provider addresses, buckets, re-provide.
6. **P1:** IPNS sequence persistence; AutoNAT encoder length fix; observedAddr/protocols in Identify; `/ipfs/id/push/1.0.0`.
7. **P2:** Relay v2 + AutoNAT client + DCUtR hole punching; WebTransport/WebRTC-direct; resource manager; fuzz targets; expand HTTP API + CLI surface to Kubo parity.
8. **Cross-cutting:** Enable disabled multi-node tests only after root causes fixed; add Kubo interop tests for each newly claimed capability (per evidence policy).

## 6. Compliance posture vs evidence policy

Per `ipfs-compatibility-matrix.json`, "A capability is conformant only when its matrix entry cites an interoperable test against the target implementation." On that standard, **no feature is currently conformant** — all are `partial`/`planned` with source evidence only. The matrix should not be upgraded to `conformant` until the Kubo interop harness passes for the relevant capability.

## 7. Artifacts reviewed

- `PROTOCOL_GAPS.md`, `PROGRESS_UPDATE.md`, `RESUME_PLAN.md`, `NEXT_PLAN.md`, `TODO.md`
- `ipfs-compatibility-profile.json`, `ipfs-compatibility-matrix.json`
- `test/scripts/test_kubo_interop.sh`, `test/kubo_interop_vectors.json`
- Kubo `core/commands/root.go`, `core/corehttp/commands.go`
- c-ipfs `main/main.c`, `core/http_request.c`, `core/api.c`, `transport/*`, `ipld/dag_cbor.c`, `namesys/*`, `exchange/bitswap/*`, `routing/*`, `c-libp2p/v2/*`
