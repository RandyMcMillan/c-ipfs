# Major Protocol Gaps — c-ipfs vs Kubo v0.43.0

**Compiled:** 2026-09-04  
**Revised:** 2026-11-27 (statuses re-derived from source; added P0 #5 and P1 #12–#14, renumbered former P1 #5–#10 and P2 #11–#17 accordingly)  
**Purpose:** Single-source reference for every remaining gap that blocks full spec compliance and Kubo interoperability. Each gap includes the specific file/area where work is needed, the Kubo behavior we must match, and an estimated complexity.

---

## How to read this file

- **P0** — Blocks Kubo interop today. Fix first.
- **P1** — Required for a production-grade node. Fix second.
- **P2** — Nice-to-have optimizations and extended protocol support.
- **Status:** `not started` | `scaffold` | `partial` | `needs wiring` | `done`

---

## P0 — Kubo Interop Blockers

### 1. Security Protocol: Noise XX (or TLS 1.3)
- **Status update (2026-10-19):** `done` — Outbound v2 Noise XX handshake now completes against Kubo v0.43.1 (Ed25519 identity) and is covered by a CI test. The legacy dialer completes multistream → Noise → Yamux → Identify, and `ipfs swarm connect /ip4/.../tcp/.../p2p/<kubo>` exits 0. Inbound v2 listener (`ipfs_v2_listen_handler` via `core/null.c`) also runs Noise XX → Yamux → Identify. Ed25519 remote identity signatures verify the required `noise-libp2p-static-key:` prefix in both `transport/noise_v2_bridge.c` and `c-libp2p/v2/src/conn/noise_callbacks.c`. Debug prints are kept and gated by `DEBUG=1`.
- **Root cause:** The legacy c-libp2p stack only speaks SECIO. Kubo v0.43.0 removed SECIO entirely.
- **What Kubo does:** Offers `/noise` as the only security protocol on incoming connections. Expects initiators to perform a Noise_XX_25519_ChaChaPoly_SHA256 handshake with libp2p-specific payloads.
- **What we need:**
  1. ✅ Add libp2p-specific payload extensions — Done in `transport/noise_v2_bridge.c` and `c-libp2p/v2/src/conn/noise_callbacks.c`. Matches Kubo/go-libp2p exactly.
  2. ✅ Wire v2 Noise into the **inbound listener** path (`core/null.c` `ipfs_null_listen`) so accepted connections run multistream → Noise → Yamux → Identify instead of raw SECIO.
  3. ✅ Verify Ed25519 as well as RSA identity signatures during the Noise handshake.
  4. ✅ Fix Noise_XX nonce handling so each Encrypt/Decrypt under the same `temp_k` session increments the ChaCha20-Poly1305 nonce, matching `github.com/flynn/noise`.
  5. ✅ Fix legacy dialer muxer/identify negotiation over the Noise bridge so `swarm connect` completes against Kubo. Done in `c-libp2p/yamux/yamux.c` (send WINDOW_UPDATE+SYN on new streams) and `c-libp2p/yamux/session.c` (store inbound streams in session slots).
  6. Replace or augment the legacy `libp2p_conn_dialer_join_swarm` path in the main daemon so it uses the v2 stack consistently.
- **Files:** `c-libp2p/v2/src/conn/noise.c`, `c-libp2p/v2/src/conn/noise_callbacks.c`, `transport/noise_v2_bridge.c`, `c-libp2p/conn/dialer.c`, `core/null.c`, `core/daemon.c`, `core/bootstrap_impl.c`
- **Complexity:** High

### 2. Multistream Select 2.0 / Early Muxer Negotiation
- **Status:** `done` — `libp2p_stream_get_latest_stream` now recognizes `STREAM_TYPE_BRIDGE` and keeps bridge streams from being mistaken for raw `ConnectionContext` streams. — Outbound dialer chains multistream correctly:
  TCP → `/multistream/1.0.0` → `/noise` → Noise handshake → `/multistream/1.0.0` → `/yamux/1.0.0`.
  **Blocked by bridge stream bug:** `libp2p_stream_get_latest_stream` in `c-libp2p/net/stream.c` assumes `STREAM_TYPE_RAW` means `ConnectionContext*`. The Noise bridge stream (`transport/stream_bridge.c`) also uses `STREAM_TYPE_RAW` but holds `bridge_context_t`. When the swarm thread reads the multistream ack from Kubo, `libp2p_stream_get_latest_stream` reads garbage/NULL for `session_context`, so the multistream handler never updates the ack status and the dialer times out.
- **Root cause:** `libp2p_stream_get_latest_stream` initially assumed `STREAM_TYPE_RAW` always carried a `ConnectionContext`; bridge streams from `ipfs/transport/stream_bridge.c` also used `STREAM_TYPE_RAW` but held a `bridge_context_t`.
- **Resolution:** Both `c-libp2p` and `c-ipfs` now classify bridge streams as `STREAM_TYPE_BRIDGE`, so multistream ack reads over a bridged Noise connection continue to use the correct parent stream.
- **Files:** `c-libp2p/net/stream.c`, `transport/stream_bridge.c`
- **Complexity:** Low

### 3. Identify Protocol (/ipfs/id/1.0.0)
- **Status update (2026-11-27):** `done` (with caveats) — Identify is wired into the live daemon. Both inbound paths (TCP via `ipfs_v2_listen_handler`, QUIC via `ipfs_v2_quic_listen_handler`, both in `core/v2_listen.c`) negotiate `/ipfs/id/1.0.0` on incoming yamux/QUIC streams and respond with `libp2p_identify_send_response`. The response always carries protocolVersion (`ipfs/0.1.0`) and agentVersion (`c-ipfs/0.1.0`) plus publicKey and listenAddrs (`c-libp2p/v2/src/identify/identify_v2.c:90-127`).
- **Remaining caveats:**
  - Field 3 (protocols) and field 4 (observedAddr) are decoded on receive but **never populated on send** — no observed-address NAT feedback, and peers cannot discover our protocols via Identify.
  - `/ipfs/id/push/1.0.0` is not implemented.
- **Files:** `c-libp2p/v2/src/identify/identify_v2.c`, `core/v2_listen.c`
- **Complexity:** Low for field population; Medium for id/push

### 4. Repo Version Migration (12 → 18)
- **Status:** `done` — `IPFS_REPO_VERSION` is already 18 in `include/ipfs/repo/fsrepo/fs_repo.h`, matching Kubo v0.43.0. `repo/fsrepo/fs_repo_version.c` implements best-effort migration (writes v18 if missing, upgrades older versions). `fs_repo.c` accepts versions 12-18 with a compatibility warning.
- **Root cause:** Previously thought to be 12; actually already at 18.
- **What Kubo does:** Refuses to open repos with version < 18. Has migration tools (`ipfs repo fsck`, `ipfs daemon --migrate`).
- **What we need:** ✅ Already compatible. No further work required.
- **Files:** `include/ipfs/repo/fsrepo/fs_repo.h`, `repo/fsrepo/fs_repo_version.c`, `repo/fsrepo/fs_repo.c`
- **Complexity:** N/A

### 5. Inbound Protocol Dispatch (kad/bitswap handlers orphaned)
- **Status (2026-11-27):** `needs wiring` — the single most impactful runtime gap found in the code re-assessment.
- **Root cause:** two protocol stacks exist. The v1 swarm vector still builds inbound handlers for kad, bitswap, journal, multistream, yamux, mplex, secio, identify (`core/ipfs_node.c:42-107`, `libp2p_swarm_new` at `core/ipfs_node.c:157,238`), but the daemon accept loop (`core/null.c:288`) hands every accepted TCP connection to `ipfs_v2_listen_handler`, which dispatches exactly one protocol — `/ipfs/id/1.0.0` — and closes everything else (`core/v2_listen.c:112-118`). The QUIC listener does the same (`core/v2_listen.c:215-219`). The v1 connection path that would have dispatched to the handler vector is commented out (`core/null.c:290-299`).
- **What Kubo does:** dials `/ipfs/kad/1.0.0` and `/ipfs/bitswap/1.2.0` streams on demand to any peer advertising those protocols.
- **Consequence today:** c-ipfs can fetch from Kubo (outbound kad/bitswap work) but cannot serve blocks or answer DHT queries. The node is invisible as a provider even when it has the data.
- **What we need:** route v2 inbound streams to the kad/bitswap message handlers (move the handlers out of the v1 vector or add a v2 dispatch table), for both the TCP and QUIC listeners.
- **Files:** `core/v2_listen.c`, `core/ipfs_node.c`, `exchange/bitswap/bitswap.c`, `c-libp2p/routing/dht_protocol.c`
- **Complexity:** Medium

---

## P1 — Production-Grade Node Requirements

### 6. Yamux Window Updates & Ping/GoAway
- **Status update (2026-11-27):** `partial` — WINDOW_UPDATE is now implemented: new streams open with WINDOW_UPDATE+SYN (required for go-libp2p interop, `c-libp2p/yamux/yamux.c:437-446`), FIN closes channels (`c-libp2p/yamux/yamux.c:717`), and a separate v2 yamux session exists (`c-libp2p/v2/src/conn/yamux.c`). PING and GO_AWAY frames remain unhandled in both implementations.

### 7. DNSADDR Bootstrap Resolution
- **Status update (2026-09-04):** c-ipfs now recursively resolves dnsaddr TXT records and materializes /dns4 records into IP4 peers with peer IDs (`transport/dnsaddr_resolver.c`, `repo/config/bootstrap_peers.c`). Remaining: wire the resolver robustly into bootstrap peer construction and tests.
- **Status:** `partial` — recursive DNSADDR resolver runs from bootstrap peer construction and now materializes `/dns4` records into `/ip4` peers with peer IDs (`repo/config/bootstrap_peers.c`, `transport/dnsaddr_resolver.c`). Remaining: end-to-end targeted tests.
- **Root cause:** c-multiaddr does not have a `dnsaddr` protocol code.
- **What Kubo does:** Resolves `/dnsaddr/bootstrap.libp2p.io` via DNS TXT records to discover actual peer multiaddrs at runtime.
- **What we need:**
  1. Add `dnsaddr` (code 56) to `c-libp2p/c-multiaddr/protocols.c` and `protoutils.c`.
  2. Implement DNS TXT resolution in `core/bootstrap_dns.c` (user provided a resolver scaffold).
  3. Wire resolved IP4 multiaddrs into the bootstrap loop.
- **Files:** `c-libp2p/c-multiaddr/protocols.c`, `c-libp2p/c-multiaddr/protoutils.c`, `core/bootstrap_impl.c`, `repo/config/bootstrap_peers.c`
- **Complexity:** Low-Medium

### 8. Kademlia DHT Standard Compliance
- **Status update (2026-11-27):** `partial` — message codec and handlers complete for all 6 kad/1.0.0 message types (`c-libp2p/routing/dht_protocol.c:494-513`), but three behavioral gaps remain in `routing/online.c`: (1) iterative lookup terminates after **2 rounds** regardless of remaining closeness (`routing/online.c:122,329`) — Kubo iterates until no closer peers return; (2) `Provide` sends ADD_PROVIDER to **all** connected peers instead of the K closest to the key (`routing/online.c:439-456`); (3) the advertised provider address is hardcoded `/ip4/127.0.0.1/tcp/…` (`routing/online.c:404-412`) — unreachable to remote peers; Kubo uses observed addresses. Inbound handlers are additionally unreachable at runtime (see P0 #5).
- **Root cause:** `routing/k_routing.c` and `c-libp2p/routing/dht.c` use a simplified lookup that doesn't always return the K closest peers.
- **What Kubo does:** Strictly follows the libp2p Kademlia spec: alpha=3 parallel queries, K=20 bucket size, proper bucket splitting, XOR distance metric.
- **What we need:**
  1. Verify XOR distance computation matches the spec.
  2. Implement alpha-parallelism for FIND_NODE.
  3. Add provider record expiration and re-provide logic.
- **Files:** `routing/k_routing.c`, `c-libp2p/routing/dht.c`, `c-libp2p/routing/dht_protocol.c`
- **Complexity:** High

### 9. Bitswap 1.2.0 Session & Presence
- **Status update (2026-11-27):** `partial` — the session layer this gap originally called for now exists: want manager, wantlist queues, futures, peer request queue, and a decision engine (`exchange/bitswap/want_manager.c`, `wantlist_queue.c`, `future.c`, `peer_request_queue.c`, `engine.c`). Wire format covers want-have/want-block/cancel/priority/wantType/sendDontHave, the `full` flag, payload blocks with CID prefix, and blockPresence (`exchange/bitswap/message.c`). Outbound fetch dials `/ipfs/bitswap/1.2.0` (`exchange/bitswap/network.c:39`).
- **Remaining gap:** the inbound handler is built into the orphaned v1 vector (see P0 #5), so the engine only runs for locally-originated fetches; serving blocks to peers is dead at runtime. Session dedup, retry policy, and provider/DHT fallback remain unverified.
- **Files:** `exchange/bitswap/network.c`, `exchange/bitswap/engine.c`, `core/v2_listen.c` (dispatch)
- **Complexity:** High

### 10. DAG-CBOR Codec
- **Status:** `not started`
- **Root cause:** Only DAG-PB and raw codecs exist.
- **What Kubo does:** Stores and traverses DAG-CBOR objects natively (used by IPNS, some IPLD apps).
- **What we need:** Add a CBOR encoder/decoder in `ipld/dag_cbor.c`. Validate against Kubo's `dag put` / `dag get`.
- **Files:** `ipld/dag_cbor.c` (exists but stubbed)
- **Complexity:** Medium

### 11. Signed IPNS Records (v2)
- **Status update:** IPNS V2 signing, publishing, and resolution now use publisher-embedded public keys, LMDB storage for >511-byte records, IPNS-name/public-key binding, and signature verification over V2 record data. Core V2 round-trip checks pass (`e0e7400`).
- **Status update (2026-09-04):** V2 protobuf now carries the optional data field; publisher/resolver sign and verify `ipns-signature:` + canonical record data (`namesys/pb.c`, `namesys/publisher.c`, `namesys/resolver.c`, `namesys/verify.c`).
- **Status update (2026-11-27):** publish path confirmed in code: stores the record locally, then sends PUT_VALUE to the 10 nearest peers (`namesys/publisher.c:384`). **Defect:** sequence is always 1 and never persisted or incremented (`namesys/publisher.c:243-248`) — successive publishes do not supersede and republish-after-expiry can conflict; Kubo increments a persisted sequence per publish.
- **Status:** `partial` — `namesys/publisher.c` and `namesys/resolver.c` handle basic IPNS but not the modern v2 record format.
- **Root cause:** The codebase uses an older IPNS protobuf format.
- **What Kubo does:** Publishes and resolves IPNS records with v2 signatures (extra validation fields, EOL/validity).
- **What we need:** Update `namesys/pb.c` and `namesys/verify.c` to handle v2 records.
- **Files:** `namesys/pb.c`, `namesys/verify.c`, `namesys/publisher.c`, `namesys/resolver.c`
- **Complexity:** Medium

### 12. Ping Protocol (`/ipfs/ping/1.0.0`)
- **Status (2026-11-27):** `not started`.
- **Root cause:** `ipfs ping` and the peer-maintenance loop (`core/null.c:144-149`) send a DHT `MESSAGE_TYPE_PING` over an open kad stream (`routing/online.c:470-504`) instead of opening a `/ipfs/ping/1.0.0` stream and echoing 32-byte payloads.
- **What Kubo does:** `ipfs ping` uses the dedicated ping protocol; DHT-client peers do not answer kad PING messages.
- **Consequence:** cross-implementation `ipfs ping` fails in both directions.
- **Files:** new handler near `core/ping.c`, dispatch in `core/v2_listen.c`
- **Complexity:** Low

### 13. NAT Traversal (Relay v2 / AutoNAT / DCUtR)
- **Status (2026-11-27):** `scaffold`.
- **What exists:** config flags and relay-hint storage (`c-libp2p/discovery/discovery.c:98-124,222-229`); AutoNAT DialRequest/DialResponse protobuf encoders (`c-libp2p/autonat/autonat.c`).
- **What is missing:** the `/libp2p/circuit/relay/0.2.0/hop` + `/stop` handlers, the AutoNAT protocol handler and reachability probing, and the `/libp2p/dcutr` hole-punch protocol. No dialer support for `/p2p-circuit` addresses.
- **Known defect:** the AutoNAT DialResponse body length is written as a single byte (`c-libp2p/autonat/autonat.c:51-62`) — overflows for bodies >255 bytes; statusText/address fields are dropped.
- **Files:** `c-libp2p/autonat/autonat.c`, `c-libp2p/discovery/discovery.c`, new relay module
- **Complexity:** High

### 14. Identify Completion (protocols, observedAddr, id/push)
- **Status (2026-11-27):** `partial` (caveats carried from P0 #3).
- **What we need:** populate field 3 (protocols we serve) and field 4 (observedAddr) in `libp2p_identify_send_response` (`c-libp2p/v2/src/identify/identify_v2.c:90-127`); implement `/ipfs/id/push/1.0.0` for address-change pushes.
- **Consequence until done:** no observed-address NAT feedback; peers must guess our protocols.
- **Files:** `c-libp2p/v2/src/identify/identify_v2.c`, `c-libp2p/v2/src/identify/identify_v2_ipfs.c`
- **Complexity:** Low-Medium

---

## P2 — Extended Protocol Support & Optimizations

### 15. QUIC Transport (Interop Verification)
- **Status update (2026-11-27):** `partial` — no longer a scaffold. lsquic-based dial (`c-libp2p/v2/src/net/quic_dial.c`) and listen (`c-libp2p/v2/src/net/quic_listen.c`) are wired into the daemon behind `HAS_LSQUIC`: the listener thread starts per configured `/quic-v1` swarm address (`core/null.c:156-224`) and serves Identify. libp2p TLS 1.3 (`c-libp2p/v2/src/conn/tls.c`, `core/null.c:173`) is used on the QUIC path.
- **What we need:** end-to-end interop verification against Kubo (handshake + identify + stream dispatch after P0 #5); then serve non-Identify protocols on inbound QUIC streams.
- **Files:** `c-libp2p/v2/src/net/quic_dial.c`, `c-libp2p/v2/src/net/quic_listen.c`, `core/v2_listen.c`
- **Complexity:** Medium (verification) / High (full parity)

### 16. WebSocket Transport (Listener + Interop)
- **Status update (2026-11-27):** `partial` — dial side implemented: `ws_dial` (`c-libp2p/v2/src/net/ws_dial.c`), a ws transport (`transport/ws_transport.c`), and a registry fallback used by swarm-connect (`core/http_request.c:498`). The daemon never starts the listener (`ws_listen` at `transport/ws_transport.c:127` has no caller in the daemon path), and plain `/dns4/…/ws` resolution is unverified.
- **What we need:** start WS listeners from configured swarm addrs; verify against Kubo's `/ws` listener.
- **Files:** `transport/ws_transport.c`, `core/null.c`, `core/http_request.c`
- **Complexity:** Medium

### 17. GossipSub / PubSub
- **Status update (2026-11-27):** `scaffold` — with concrete wire defects that must be fixed before any wiring work:
  1. GRAFT/PRUNE encoders use ControlMessage field numbers 4/5 (`pubsub/gossipsub.c:70,101`); the spec numbers graft=3, prune=4. Encoded messages are unreadable by conforming peers.
  2. Topic string is `/meshsub/1.0.0` (`pubsub/gossipsub.c:6`); Kubo v0.43 speaks `/meshsub/1.1.0`.
  3. No `/meshsub/*` protocol handler is registered anywhere; only unit tests call the encoders (`test/testit.c:262-263`).
- **What we need:** fix the field numbers, move to `/meshsub/1.1.0`, implement the full Message RPC (subscriptions, publish, ihave/iwant), mesh management and scoring; register the handler in the daemon dispatch.
- **Files:** `pubsub/gossipsub.c`, `pubsub/ipns_pubsub.c`, `core/v2_listen.c`
- **Complexity:** High

### 18. HTTP Gateway
- **Status update:** c-ipfs also resolves `/ipns/<name>` before serving `/ipfs/<cid>` in the gateway path (`core/api.c`), with an in-process regression test (`2a14553`).
- **Status:** `partial` — in-process HTTP `/ipfs/<cid>` serving exists.
- **Status update (2026-10-14):** Gateway now also parses HTTP `Range`, returns `206 Partial Content` with `Content-Range`, supports byte/suffix/open-ended ranges, returns `416 Range Not Satisfiable`, and sends `Access-Control-Allow-Origin: *` (`core/api.c`, `include/ipfs/core/api.h`). Directory listings, DNSLink, and trustless-gateway headers remain open.
- **What we need:** Implement the remaining Kubo-compatible gateway features (range requests, content-type, COS, `ipns/name` resolution) beyond in-process serving.
- **Files:** `core/api.c`, `core/http_request.c` (new gateway handlers)
- **Complexity:** Medium

### 19. Resource Manager / Connection Gating
- **Status:** `not started`
- **What Kubo does:** Limits concurrent connections, inbound/outbound bandwidth, and protocol-specific streams via the go-libp2p resource manager.
- **What we need:** Add connection limits, memory limits, and per-protocol stream caps.
- **Files:** New module `resource/` or additions to `core/daemon.c`
- **Complexity:** Medium

### 20. Fuzzing & Security Hardening
- **Status:** `not started` — note: `fuzz/` now contains harness stubs (`fuzz_cid_decode.c`, `fuzz_multibase.c`, `fuzz_http_request.c`, `fuzz_multistream.c`, `fuzz_protobuf.c`, `fuzz_varint.c`, `fuzz_cid.c`); none are wired into CI or exercised against Kubo vectors.
- **What we need:** Wire fuzz targets into CI. Fuzz CID parsing, multistream negotiation, protobuf decoding, and HTTP API inputs.
- **Files:** `fuzz/`
- **Complexity:** Medium

### 21. FFI Progress Callbacks
- **Status:** `partial` — `ipfs_ffi_unixfs_add_bytes_with_progress` reports the initial, intermediate 256 KiB, and final progress boundaries for the full import, with existing unit coverage in `test/ffi/test_ffi.h`.
- **What we need:** Add `ipfs_ffi_unixfs_add_bytes_with_progress` to the FFI header; chunk large inputs and fire the callback after each chunk.
- **Files:** `ffi/ffi.c`, `include/ipfs/ffi/ffi.h`, `importer/importer.c`
- **Complexity:** Low-Medium

---

## Quick Reference: What Works Right Now

| Feature | Status | Evidence |
|---------|--------|----------|
| C FFI library interface | Done | 6 FFI tests pass; API mirrors Kubo FFI |
| CIDv0/v1, multihash, multibase | Partial | Unit tests pass |
| DAG-PB blocks | Partial | Unit tests pass |
| UnixFS import/export | Partial | Unit tests pass |
| FlatFS / LMDB repo | Partial | Unit tests pass |
| TCP transport + multistream | Partial | v2 stack live in daemon (IPv4 listen, v4/v6 dial) |
| SECIO | Dead weight | Still registered (`core/ipfs_node.c:46`) but never negotiated; delete |
| Yamux | Partial | WINDOW_UPDATE+SYN, FIN work; PING/GO_AWAY unhandled |
| `ipfs init` | Fixed | Empty-dir bug resolved |
| `ipfs swarm peers` | Done | Returns JSON peer list |
| `ipfs add/cat/get/id` | Partial | Basic smoke tests pass |
| `ipfs ping` | Wire-incompatible | Sends DHT PING, not `/ipfs/ping/1.0.0` (P1 #12) |
| QUIC (quic-v1) | Partial | Dial+listen wired behind `HAS_LSQUIC`; interop unverified (P2 #15) |
| WebSocket | Partial | Dial fallback only; no listener (P2 #16) |
| Identify | Done (caveats) | Live in daemon; protocols/observedAddr fields and id/push missing (P1 #14) |
| Bitswap | Partial | Full wire format + engine; inbound dispatch dead (P0 #5) |
| DHT (kad/1.0.0) | Partial | All 6 message types; 2-round lookup cap, provide-to-all, 127.0.0.1 provider addr (P1 #8) |
| Noise XX | Done | Inbound + outbound handshake completes against Kubo; `swarm connect` exits 0 |
| Inbound kad/bitswap dispatch | Needs wiring | v2 listener serves Identify only (P0 #5) |
| Gossipsub | Scaffold — wire-broken | GRAFT/PRUNE field numbers off, wrong version string, no handler (P2 #17) |

---

## Recommended Next Session Order

1. **P0 #5 — Wire inbound dispatch** so v2 inbound streams reach the existing kad/bitswap handlers (TCP and QUIC listeners, `core/v2_listen.c`). This unblocks serving content and answering DHT queries.
2. **P1 #12 — Add `/ipfs/ping/1.0.0`** so `ipfs ping` interoperates with Kubo.
3. **Verify QUIC interop (P2 #15)** against a live Kubo peer behind `HAS_LSQUIC`.
4. **Fix gossipsub wire defects (P2 #17)** before any pubsub wiring: field numbers, `/meshsub/1.1.0`, then register the handler.
5. **P1 #14 — Populate Identify protocols/observedAddr** and add `/ipfs/id/push/1.0.0`.
6. **P1 #8 — Kademlia behavior fixes:** unround-capped lookup, provide-to-closest, observed provider addresses.
7. **P1 #11 — IPNS sequence persistence** (always-1 sequence today).
