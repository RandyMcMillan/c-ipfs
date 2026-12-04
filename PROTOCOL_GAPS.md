# Major Protocol Gaps — c-ipfs vs Kubo v0.43.0

> **This is the single source of truth for protocol gaps and the implementation
> plan.** Older planning/status docs (`GAPS.md`, `NEXT_PLAN.md`, `TODO*.md`,
> `RESUME_PLAN.md`, `PROGRESS_UPDATE.md`, `PROTOCOL_COMPLIANCE_REPORT.md`,
> `PROTOCOL_GAP_REPORT_P0_1_to_P0_4.md`, `IPFS.md`) were consolidated here and
> moved to [`docs/archive/`](docs/archive/) on 2026-11-30 — do not update them.
> Structured status also lives in `ipfs-compatibility-matrix.json`.

**Compiled:** 2026-09-04  
**Revised:** 2026-11-30 (circuit relay v2 protocol COMPLETE + verified end-to-end in both roles — server: kubo reserves/dials-through/pings on c-ipfs relay (`test/scripts/test_kubo_relay.sh`); client: c-ipfs 3-node reserve+CONNECT+echo. AutoNAT dial-back server + Identify advertisement of relay/autonat landed. Relay codec API aligned (bare=body / `*_frame`=framed). c-multiaddr gained modern protocol parsing — but see #23: its binary encoding is NOT varint-compliant for codes ≥128. **Top remaining implementation gaps recorded this pass: #22 crypto key-type coverage and P1 #8 DHT iterative-lookup client.**)
**Prior:** 2026-11-27 (v0.1.27: relay v2 codecs+hop RESERVE handler; two new P0 c-libp2p blockers found — v2 yamux server stream_open, v2 noise buffered-plaintext desync; QUIC interop landed v0.1.25)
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
- **Status (2026-11-27, v0.1.22 / v0.1.25):** `done` — v2 inbound dispatch serves kad, bitswap, and ping on both transports.
- **Root cause (historical):** two protocol stacks existed. The v1 swarm vector built inbound handlers (`core/ipfs_node.c:42-107`), but the daemon accept loop handed every accepted connection to `ipfs_v2_listen_handler`, which served only Identify. The v1 connection path that would have dispatched to the handler vector was commented out (`core/null.c:290-299`).
- **Resolution:** `core/v2_dispatch.c` adapts v2 streams (TCP yamux and QUIC) to the v1 handler vector: msgio varint framing for kad/bitswap, raw mode for ping, fabricated session context with peer attribution. The TCP session thread (`core/v2_listen.c:93-131`) attributes peers from the Noise handshake; the QUIC listener (`core/v2_listen.c:204-290`) attributes them from the TLS certificate via the c-libp2p verify-callback FIFO, and attaches the connection's remote multiaddr to the peerstore so the bitswap engine can dial back. Kubo fetches blocks from c-ipfs over both TCP (v0.1.22) and QUIC (v0.1.25, `test/scripts/test_quic_interop.sh`).
- **Files:** `core/v2_dispatch.c`, `core/v2_listen.c`, `core/null.c`, `exchange/bitswap/network.c`
- **Complexity:** (resolved)

---

## P1 — Production-Grade Node Requirements

### 6. Yamux Window Updates & Ping/GoAway
- **Status update (2026-11-30):** `done (v2)` — the v2 yamux (`c-libp2p/v2/src/conn/yamux.c`) is the live implementation and kubo+Helia-verified: WINDOW_UPDATE flow control, SYN-ACK (with the 1s deadline shim for JS-yamux), FIN on DATA and on WINDOW_UPDATE frames (js-yamux), RST handling, PING answered (`yamux_handle_control_frame`), GO_AWAY terminates the session cleanly. Remaining polish: we never INITIATE keepalive pings (idle-session liveness relies on the peer) and never send GO_AWAY on shutdown. The legacy v1 yamux (`c-libp2p/yamux/`) is only used by the legacy dialer.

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
- **Status (2026-12-01, late):** `iterative lookup + stranger fetch WORKING — test_dht_chain.sh green` — the 3-node acceptance chain (A↔B↔C, A and C never connected) passes: A's FindProviders iterates through B, dials stranger C on demand, and fetches the block byte-exact. Landed to get there:
  1. **dial-on-demand kad**: `dht_v2_send_receive` (routing/online.c) runs queries over the v2 cached-session stack (`ipfs_v2_dial_cached` + per-query `/ipfs/kad/1.0.0` stream, msgio framing); Provide/announce rides the same path (`ipfs_routing_online_announce_nearest`) — the legacy `join_swarm` dialer can no longer establish sessions and is now only a bounded last resort.
  2. **wire correctness**: keys normalized to the FULL multihash everywhere (CIDv0 passed bare digests; provider records key on the multihash); FindPeer converts base58 ids to raw multihash for the wire; the alpha=3 distance comparator XORs raw multihash bytes (was base58 ASCII) without strlens on non-NUL-terminated peer ids.
  3. **crash fixes**: `libp2p_message_free` called the CHAIN-freeing `libp2p_utils_linked_list_free` per node (use-after-free with ≥2 list entries — the kad-responder crash) and freed closer-peer copies with live sessions attached; `swarm connect` freed the peerstore's INTERNAL peer.
  4. **delivery fixes**: bitswap's peer-request processor parked forever in a timeout-0 legacy connect (starved all want delivery); provider→requester replies now use the v2 LISTENER session registry (`ipfs_v2_listen_session_find`) when the requester has no dialable address; the v2 listener registers inbound peers in the peerstore (engines that walk it never saw dial-in-only peers); bitswap want processing always runs DHT discovery (the `if (!sent)` gate hid stranger content).
- **Remaining for full kubo parity:** K-bucket routing table (peerstore walk stands in), alpha-PARALLEL queries (ours are sequential per round), provider record expiration/reprovide-on-interval (config parse + startup pass), FIND_NODE value path polish, and the kubo-as-middle-node variant of the chain test.
- **Files:** `routing/online.c`, `routing/k_routing.c`, `exchange/bitswap/{network,wantlist_queue,peer_request_queue}.c`, `core/{v2_listen,http_request}.c`, `c-libp2p/record/message.c`, `test/scripts/test_dht_chain.sh`
- **Complexity:** High (core done)

### 8a. Public-network retrieval (empirical status)
- **Tested 2026-12-02 (wss unlocked):** `bootstrap + lookup + wss dialing all live; e2e fetch completion is the last step` — the full chain now works piecewise against the live network: v2 bootstrap (5+ sessions), alpha-parallel iterative lookup finding kubo's provider set in ~17-30s, and — new — **wss provider dialing** (#16 rewrite): `wss connection to <public-provider>:4443 established` with the full multistream+noise+yamux pipeline flowing, wired into both the bitswap send and the kad query path. libwebsockets rebuilt with TLS (OpenSSL; HTTP3 off — it force-selects GNUTLS). The remaining step is the end-to-end fetch inside the 240s window: wants now reach wss-only pinning providers (the reliable hosts for the test CID); completion depends on the response path over those sessions under load. Chain to green: the remaining misses are network variance, not transport gaps — provider records intermittently arrive WITHOUT addrs (responder-dependent; kubo tolerates it by having webtransport/QUIC/circuit-dial and a warm routing table), and the 13-addr records that do arrive often lead with forms we now skip (p2p-circuit) or dial last (QUIC in no-lsquic builds). Landed on this leg: per-address-class send failover (TCP -> WS -> QUIC -> head-addr cache probe, instead of committing to one addr), /p2p-circuit addrs skipped for direct dials, /dns6 and /tls/ws (AutoTLS) parsed as TLS websocket, ws/wss counted as dialable in the lookup's early-exit gate (a Pinata wss record used to keep the lookup iterating to exhaustion), and provider-record addr probes under DEBUG_dht_lookup. Kubo control: fetches the test CID in ~3s; our lookup finds the same provider set; a green run needs one addrs-carrying record whose forms we dial — the wss path is verified end-to-end (wants flow over cached wss sessions) and lands whenever the Pinata record arrives with its addr. Earlier legs: see the fix batches `bd7de7e`/`67942a9`/`e8648b6`/`5a8bf8f`/`c3e92ae`/`8d933e1` and c-multiaddr `aedcc61`. CI: `public-fetch` job tracks this.

### 9. Bitswap 1.2.0 Session & Presence
- **Status update (2026-11-27):** `partial` — the session layer this gap originally called for now exists: want manager, wantlist queues, futures, peer request queue, and a decision engine (`exchange/bitswap/want_manager.c`, `wantlist_queue.c`, `future.c`, `peer_request_queue.c`, `engine.c`). Wire format covers want-have/want-block/cancel/priority/wantType/sendDontHave, the `full` flag, payload blocks with CID prefix, and blockPresence (`exchange/bitswap/message.c`). Outbound fetch dials `/ipfs/bitswap/1.2.0` (`exchange/bitswap/network.c:39`).
- **Remaining gap:** the inbound handler is built into the orphaned v1 vector (see P0 #5), so the engine only runs for locally-originated fetches; serving blocks to peers is dead at runtime. Session dedup, retry policy, and provider/DHT fallback remain unverified.
- **Files:** `exchange/bitswap/network.c`, `exchange/bitswap/engine.c`, `core/v2_listen.c` (dispatch)
- **Complexity:** High

### 10. DAG-CBOR Codec
- **Status (2026-11-30):** `decode/retrieval verified vs kubo; encode round-trip + dag put/get CLI remaining` — `ipld/dag_cbor.c` (468 lines) is real (value model, tag-42 links, encode+decode), not a stub. `ipfs cat <dag-cbor-cid>` now returns raw block bytes (non-UnixFS leaf fallback added to `ipfs_exporter_cat_node`) and matches `kubo block get` byte-for-byte (`test_kubo_dag.sh` Test 4). Remaining: `ipfs dag put/get` CLI and encode-side parity.
- **Status (2026-12-01):** `retrieval + cat VERIFIED vs kubo (test_kubo_dag.sh Test 4 green)` — a four-layer bug chain closed: (1) `CID_DAG_CBOR` is 0x71 — 0x51 is plain cbor, a mid-hunt "fix" briefly broke decode; (2) CIDv1 keeps the FULL multihash in `cid->hash` (identity round-trip + to_string depend on it) — new `ipfs_cid_digest()` gives consumers the bare digest; (3) new `ipfs_exporter_get_node_with_cid()` passes the REAL CID to bitswap (v0-only wants could never match a v1 response) and keeps non-dag-pb blocks raw; (4) `ipfs_bitswap_block_to_ipfs_block` had a literal TODO for CIDv1 response prefixes — blocks were silently dropped; now reconstructs version+codec+mh-header prefixes. Plus the chunked-HTTP empty-body terminal-chunk fix. Remaining for #10: `ipfs dag put/get` CLI (encode-side parity).
- **Was:** `not started`
- **Root cause:** Only DAG-PB and raw codecs exist.
- **What Kubo does:** Stores and traverses DAG-CBOR objects natively (used by IPNS, some IPLD apps).
- **What we need:** Add a CBOR encoder/decoder in `ipld/dag_cbor.c`. Validate against Kubo's `dag put` / `dag get`.
- **Files:** `ipld/dag_cbor.c` (exists but stubbed)
- **Complexity:** Medium

### 11. Signed IPNS Records (v2)
- **Status update:** IPNS V2 signing, publishing, and resolution now use publisher-embedded public keys, LMDB storage for >511-byte records, IPNS-name/public-key binding, and signature verification over V2 record data. Core V2 round-trip checks pass (`e0e7400`).
- **Status update (2026-09-04):** V2 protobuf now carries the optional data field; publisher/resolver sign and verify `ipns-signature:` + canonical record data (`namesys/pb.c`, `namesys/publisher.c`, `namesys/resolver.c`, `namesys/verify.c`).
- **Status update (2026-11-27):** publish path confirmed in code: stores the record locally, then sends PUT_VALUE to the 10 nearest peers (`namesys/publisher.c:384`). ~~**Defect:** sequence is always 1~~ **RESOLVED (verified 2026-12-02):** the publisher loads the prior record for the peer from the datastore and increments its sequence (`namesys/publisher.c:244-260`, store under the peer multihash at `:362`), so successive publishes supersede — the earlier note was stale.
- **Status:** `partial` — `namesys/publisher.c` and `namesys/resolver.c` handle basic IPNS but not the modern v2 record format.
- **Root cause:** The codebase uses an older IPNS protobuf format.
- **What Kubo does:** Publishes and resolves IPNS records with v2 signatures (extra validation fields, EOL/validity).
- **What we need:** Update `namesys/pb.c` and `namesys/verify.c` to handle v2 records.
- **Files:** `namesys/pb.c`, `namesys/verify.c`, `namesys/publisher.c`, `namesys/resolver.c`
- **Complexity:** Medium

### 12. Ping Protocol (`/ipfs/ping/1.0.0`)
- **Status update (2026-11-27, v0.1.12-v0.1.22):** `done`. Both directions green against Kubo v0.43.1: Kubo pings c-ipfs (inbound v2 listener) and c-ipfs pings Kubo (CLI via the pure v2 client stack, and the daemon's cached v2 sessions serve Kubo's reuse of a swarm-connect connection, 3/3 pongs). The v1-reuse gap is closed by the cached-v2-session work: swarm connect dials v2 and keeps the session, so reused connections are v2 end to end.
- **Status update (2026-12-01):** JS-libp2p-initiated ping fixed — `@libp2p/ping` FINs the stream immediately after sending its 32 bytes and still expects the echo (yamux half-close). `yamux_stream_write` treated a peer FIN (`ctx->closed`) as full-close and dropped the echo whenever the reader thread processed the FIN before the handler thread wrote (a race — flaky 0-1/3 pongs). Write now gates on `fin_sent` (our FIN sent / peer RST) instead of `closed` (peer FIN = read-side EOF only). Helia compat suite (`helia/compat-suite.js`) 7/7: connect, identify, pubkey, ping x3, 25-stream FIN storm, 10 concurrent raw streams, connection survival.
- **Files:** `core/ping.c`, `core/v2_dispatch.c`, `transport/swarm_dialer_v2_bridge.c` (cached sessions + client accept loop), `c-libp2p/v2/src/conn/{yamux,noise}.c`
- **Complexity:** Low

### 13. NAT Traversal (Relay v2 / AutoNAT / DCUtR)
- **Status (2026-11-30):** `relay v2 (server + client) + AutoNAT: done; DCUtR: not started` — The circuit relay v2 protocol is complete and verified end-to-end in **both roles**, and the **daemon now acts as a relay client**:
  - **Server role** (`test/scripts/test_kubo_relay.sh`): kubo A gets an AutoNAT-private verdict via c-ipfs's dial-back, reserves on the c-ipfs relay, kubo B dials A through `/p2p-circuit` and pings.
  - **Client role** (`test/scripts/test_cipfs_relay_client.sh`, 3/3): c-ipfs A autorelays on relay R at daemon startup (`IPFS_RELAY_STATIC`, `ipfs_relay_autorelay_start` → `ipfs_relay_client_reserve` over the cached persistent session), and kubo B dials A *through R's circuit* and pings — the relayed inbound connection is handled by A's `/p2p-circuit` listener (the stop handler hands it to `ipfs_v2_handle_inbound_stream`, a real swarm connection).
  - AutoNAT v1 dial-back server + Identify advertisement of hop/stop/autonat landed; relay codec aligned (bare=body / `*_frame`); the relay CONNECT peer-id (raw multihash → base58) and the c-ipfs↔c-ipfs dial deadlock (accept loop before Identify push) are fixed.
  - **JS libp2p (Helia) client role** (`test/scripts/test_helia_interop.sh`, CI `helia-interop.yml`): c-ipfs autorelays on a Helia circuit-relay-v2 server — RESERVE succeeds and Helia records the reservation. This required the yamux SYN-ACK deadline shim (JS-yamux never ACKs a new stream — see `docs/INTEROP.md` shim #1). The ~13 s connection drop that followed the reserve is fixed (js-yamux sends FIN on WINDOW_UPDATE frames, which the v2 reader dropped — `docs/INTEROP.md` resolved gaps); the connection now survives interval pings, gated by Test 3 (25 s).
- **Still missing:** autorelay reads `Swarm.RelayClient.StaticRelays` from config (done) and/or the `IPFS_RELAY_STATIC` env var, but does not yet auto-refresh reservations or advertise the circuit addr in Identify; the **circuit-dial (hop CONNECT) client is done** (2026-11-30): `swarm connect` to a `/p2p-circuit` addr runs hop CONNECT via the relay then a full noise+yamux handshake over the relayed stream (`ipfs_relay_circuit_dial`), and the DCUtR auto-trigger upgrades it — c-ipfs↔c-ipfs relay+upgrade e2e green (`test/scripts/test_cipfs_circuit_dial.sh`, in CI); `/libp2p/dcutr` auto-trigger is wired (see #24), but the connection upgrade + real-NAT verification are not done.
- **Files:** `core/relay.c`, `core/daemon.c`, `core/autonat.c`, `transport/swarm_dialer_v2_bridge.c`, `test/scripts/test_kubo_relay.sh`, `test/scripts/test_cipfs_relay_client.sh`, `c-libp2p/relay/`, `c-libp2p/autonat/`, new dcutr module
- **Complexity:** Relay server+client done; DCUtR High

### 14. Identify Completion (protocols, observedAddr, id/push)
- **Status (2026-11-30):** `done` — protocols (field 3) populated and consistent with served protocols; `/ipfs/id/push/1.0.0` receiver registered; and **observedAddr (field 4) now sent** (c-libp2p `2237a6e`): `ipfs_v2_listen_handler` captures the accepted socket's peer address (getpeername) and threads it through to `identify_v2_ipfs.c`, which encodes it as a binary multiaddr. Verified with a go-libp2p probe reading c-ipfs's Identify: `ObservedAddr=/ip4/127.0.0.1/tcp/<peer-source-port>`. This gives NAT'd peers their observed public address and is what DCUtR (#24) dials.
- **Remaining (minor):** the dialer-side and relayed (`/p2p-circuit`) Identify pass no observedAddr (only the direct TCP listener does); QUIC observedAddr is not wired.
- **Files:** `c-libp2p/v2/src/identify/identify_v2.c`, `c-libp2p/v2/src/identify/identify_v2_ipfs.c`, `c-libp2p/v2/src/peer/peerstore.c`, `core/v2_listen.c`
- **Complexity:** Low — DONE

---

## P2 — Extended Protocol Support & Optimizations

### 15. QUIC Transport (Interop Verification)
- **Status update (2026-11-27, v0.1.25):** `done` — full interop against Kubo v0.43.1 with `HAS_LSQUIC=true` (`test/scripts/test_quic_interop.sh`, all 3 tests green, twice): Kubo dials c-ipfs's QUIC listener and pings over the reused connection; c-ipfs dials Kubo over QUIC via the v2 bridge; Kubo fetches a block from c-ipfs over QUIC (bitswap want answered over a fresh QUIC dial with `/ipfs/bitswap/1.2.0` negotiated on a dedicated stream). Landed with c-libp2p `2a819e0` (handshake inference at first stream, engine serialization via `engine_lock` + `sched_yield`, TLS-certificate peer attribution with Ed25519 identity-multihash peer IDs, dial-side multi-stream support, peerstore/base58 fixes).
- **Caveats:** the send-back path opens a fresh QUIC dial per response (no cached QUIC sessions yet); CI builds default (no `HAS_LSQUIC`) so the interop script is macOS-manual for now; graceful lsquic teardown at daemon shutdown is unhardened (watch for listener-teardown SIGSEGVs).
- **Files:** `c-libp2p/v2/src/net/quic_dial.c`, `c-libp2p/v2/src/net/quic_listen.c`, `core/v2_listen.c`, `transport/swarm_dialer_v2_bridge.c`, `test/scripts/test_quic_interop.sh`
- **Complexity:** (interop done) / Medium (cached QUIC sessions, CI wiring)

### 16. WebSocket Transport (Listener + Interop)
- **Status (2026-12-02):** `ws_dial REWRITTEN on the service-thread pattern + wss/TLS working against public endpoints` — `c-libp2p/v2/src/net/ws_dial.c` is now a mirror of the ws_listen design (per-dial lws context + service thread, condvar-blocking reads, tx_m-serialized writes with the 20ms re-cancel pattern, lws diagnostics on stderr). New `libp2p_net_ws_dial_ex(host, port, use_tls)` takes dns4 hostnames (lws resolves them) and TLS with relaxed cert checks (libp2p ws does not rely on TLS for peer auth — noise authenticates over the stream). Verified live: `wss connection to <public-ip>:4443 established` against real providers, with the full multistream+noise+yamux pipeline flowing over it. Wired into the bitswap send (wss branch) and the DHT query path (`dht_v2_send_receive` falls back to /ws//wss addrs) — this is the #8a unlock for pinning-service providers. Required rebuilding libwebsockets (build-c-ipfs) with `-DLWS_WITH_SSL=ON -DLWS_WITH_HTTP3=OFF` (HTTP3 forces GNUTLS; we use OpenSSL). Remaining: e2e fetch completion over wss under the 240s window (in progress), and re-running the gated `WS_DIAL_TEST=1` kubo dial test against the rewrite.
- **Status (2026-11-30):** `listener DONE + VERIFIED vs kubo (connect/ping/identify over /ws)` — the last wedge was root-caused via lldb: `lws_cancel_service` wakes a SLEEPING poll but is dropped when the loop is awake, and `lws_service` does not honor its 50ms poll timeout (15s sleeps observed) — so a coalesced cancel parked writers holding the yamux session lock. Fix: writers use a 20ms timed wait and re-cancel on expiry (a cancel always interrupts a sleeping poll), plus a per-tick `drain_all` in the service loop. `test_kubo_ws.sh` Test 1 green repeatedly. — NEW `c-libp2p/v2/src/net/ws_listen.c`: a proper v2 WS listener (one lws context + service thread; condvar-blocking reads; per-conn `tx_m` write serialization; cross-thread writes via `lws_cancel_service` + direct drain in the wait-cancelled scan). The daemon starts a listener for every `/ws` swarm addr (`core/null.c`), feeding the standard inbound pipeline; `swarm connect` to `/ws` addrs rides `libp2p_net_ws_dial` + `ipfs_v2_session_over_stream`. Verified vs kubo over WS: connect, noise, yamux, identify push, stream dispatch, ping proposal+echo — all flow. e2e: `test/scripts/test_kubo_ws.sh` (not yet wired into CI).
- **Files:** `c-libp2p/v2/src/net/ws_dial.c`, `c-libp2p/v2/src/net/ws_listen.c`, `core/null.c`, `exchange/bitswap/network.c`, `routing/online.c`
- **Complexity:** Medium

### 17. GossipSub / PubSub
- **Update 2026-12-02 (#17a done):** strict signature verification on ALL inbound publishes (daemon handler + sub client): "libp2p-pubsub:" signable rebuilt and verified per key type (RSA via mbedTLS, Ed25519/secp256k1/ECDSA-P256 via the v2 verifiers), key-substitution guard (explicit key field must hash to `from`), Ed25519 keys derived from identity-multihash peer ids when the key field is absent. Invalid/unsigned messages are dropped and logged. Gate: test_gossipsub_signature_verify (valid/tampered/corrupt/unsigned cases) + test_kubo_pubsub.sh still green (kubo's default Ed25519 identity exercises the derived-key path). #17c DONE (2026-12-02): IPNS-over-pubsub — `ipfs name publish --pubsub <peer> <path>` builds the signed v2 record (shared builder with the DHT path so sequences advance across both), derives the spec topic (/ipns/<base32-lower-nopad(multihash)>), and publishes the binary record over gossipsub (new binary-safe ipfs_pubsub_pub_data). `ipfs name resolve --pubsub <peer> <name> [secs]` subscribes via the new callback listen API, verifies signature AND name binding (multihash of the embedded key must equal the name), first valid record wins. Along the way: the daemon gained mini-hub forwarding (verified publishes relayed to every other subscriber of the topic — the forwarding core of #17b), the sub client answers IHAVE with IWANT and GRAFTs on subscribe. Kubo 0.43 removed the ipns-pubsub UX (name resolve/publish --pubsub) and forwards remote publishes only inside its own mesh, so the gate (test_kubo_ipns_pubsub.sh, in CI) proves: A) kubo's gossipsub accepts + delivers our record on the spec topic (kubo pubsub sub), B) the full resolve path through a c-ipfs daemon hub (signature + name binding verified end to end). #17b status (2026-12-02 close-out): the mesh pieces c-ipfs's roles actually exercise are DONE — strict signature verification (#17a), daemon mini-hub forwarding between direct clients, GRAFT-on-subscribe, and IHAVE->IWANT gossip pull (#17c). What remains of "proper" gossipsub v1.1: the heartbeat loop (periodic GRAFT/PRUNE toward D_lo..D_hi for topics the daemon itself joins), peer scoring, PRUNE backoff, and fanout for unpublished topics. Deferred deliberately: in both roles c-ipfs plays today (direct client to a named peer; LAN hub for its own clients) that machinery adds complexity without changing observable behavior — the gates prove delivery end to end. Build it when c-ipfs joins large public gossip meshes (public IPNS-pubsub swarms, nostr bridges) where scoring and heartbeats govern propagation.
- **Status update (2026-11-27):** `scaffold` — with concrete wire defects that must be fixed before any wiring work:
  1. GRAFT/PRUNE encoders use ControlMessage field numbers 4/5 (`pubsub/gossipsub.c:70,101`); the spec numbers graft=3, prune=4. Encoded messages are unreadable by conforming peers.
  2. Topic string is `/meshsub/1.0.0` (`pubsub/gossipsub.c:6`); Kubo v0.43 speaks `/meshsub/1.1.0`.
  3. No `/meshsub/*` protocol handler is registered anywhere; only unit tests call the encoders (`test/testit.c:262-263`).
- **Status (2026-12-01):** `BOTH DIRECTIONS GREEN vs kubo` — four real bugs found and fixed, found by tracing kubo's own debug log + go-libp2p-pubsub v0.17 source:
  1. **Identify-push deadlock** (`core/v2_listen.c`): the session thread blocked reading the multistream header echo of its outbound identify push BEFORE starting the accept loop; any peer that never services inbound streams (our own pubsub CLI, minimal dialers) deadlocked the whole connection — this was the "self-loop hang". The push now runs in a detached thread (same pattern as the DCUtR auto-trigger).
  2. **Missing `libp2p-pubsub:` sign prefix** (`pubsub/gossipsub.c`): go signs `SignPrefix + marshal(from,data,seqno,topic)`; without the prefix every publish failed kubo's signature validation ("crypto/rsa: verification error").
  3. **`/meshsub/1.1.0` missing from our identify protocol list** (c-libp2p `identify_v2_ipfs.c`): go-pubsub only registers a peer for pubsub when identify completes WITH a pubsub protocol advertised (`peer_notify.go`), so kubo never meshed with us — subscriptions were received but inert, publishes never routed. The pubsub CLI's accept thread also now ANSWERS identify pulls (it used to close them, so identify never completed on CLI connections).
  4. **Subscription re-announce** (`core/pubsub.c`): successive CLI clients share one peer identity; the OLD connection's teardown can wipe the fresh subscription remotely (kubo `clearPeerFromTopicsState`), so the sub client re-sends its subscribe every 3s, mirroring go's resend-on-reconnect.
  Two misfixes en route, both reverted after checking `rpc.pb.go` for v0.17: `Message.seqno` is `bytes` (field 3, length-delimited) — NOT uint64 varint; and `RPC_SubOpts` is `subscribe=1 / topicid=2` — the pre-2020 `Subscription{topic=1,subscribe=2}` layout lands in kubo's unknownFields and is silently ignored (this was briefly "fixed" INTO the broken layout and back).
  Verified: `test_kubo_pubsub.sh` Test A (c-ipfs signed pub → kubo sub) + Test B (kubo pub → c-ipfs sub, our peer visible in kubo's `pubsub peers`) both pass; self-loop pub→own-daemon logs the publish.
- **What we need (remaining):** mesh management (GRAFT on subscribe, IHAVE/IWANT), signature verification of inbound publishes; IPNS-over-pubsub rides on top.
- **Files:** `pubsub/gossipsub.c`, `pubsub/ipns_pubsub.c`, `core/v2_listen.c`
- **Complexity:** High

### 18. HTTP Gateway
- **Status (2026-12-02):** `done (core)` — the daemon now binds a **dedicated gateway listener** on `Addresses.Gateway` (`core/gateway.c`, started from `core/daemon.c`): the previously in-process-only handler (`api_serve_gateway_internal`, core/api.c) serves `/ipfs/<cid>` and `/ipns/<name>` GET/HEAD with Range/206/416, content-type, CORS, and DNSLink on the classic gateway port. Verified live: plain GET, `Range: bytes=0-6` -> 206 + partial body, HEAD -> 200 with headers. Graceful skip when the port is taken or Gateway is unconfigured.
- **Remaining polish:** directory listings (HTML index rendering), trustless-gateway headers (`?format=car` etc.), subdomain gateway style.
- **Files:** `core/gateway.c` (listener), `core/api.c` (handler), `core/daemon.c` (wiring)
- **Complexity:** Medium (core done)

### 19. Resource Manager / Connection Gating
- **Plan:** see docs/PLAN_LONGTAIL.md.
- **Status:** `not started`
- **What Kubo does:** Limits concurrent connections, inbound/outbound bandwidth, and protocol-specific streams via the go-libp2p resource manager.
- **What we need:** Add connection limits, memory limits, and per-protocol stream caps.
- **Files:** New module `resource/` or additions to `core/daemon.c`
- **Complexity:** Medium

### 20. Fuzzing & Security Hardening
- **Plan:** see docs/PLAN_LONGTAIL.md.
- **Status:** `not started` — note: `fuzz/` now contains harness stubs (`fuzz_cid_decode.c`, `fuzz_multibase.c`, `fuzz_http_request.c`, `fuzz_multistream.c`, `fuzz_protobuf.c`, `fuzz_varint.c`, `fuzz_cid.c`); none are wired into CI or exercised against Kubo vectors.
- **What we need:** Wire fuzz targets into CI. Fuzz CID parsing, multistream negotiation, protobuf decoding, and HTTP API inputs.
- **Files:** `fuzz/`
- **Complexity:** Medium

### 21. FFI Progress Callbacks
- **Status:** `partial` — `ipfs_ffi_unixfs_add_bytes_with_progress` reports the initial, intermediate 256 KiB, and final progress boundaries for the full import, with existing unit coverage in `test/ffi/test_ffi.h`.
- **What we need:** Add `ipfs_ffi_unixfs_add_bytes_with_progress` to the FFI header; chunk large inputs and fire the callback after each chunk.
- **Files:** `ffi/ffi.c`, `include/ipfs/ffi/ffi.h`, `importer/importer.c`
- **Complexity:** Low-Medium

### 22. Crypto Key-Type Coverage (secp256k1 / ECDSA / Ed25519 asymmetry)
- **Priority: P1** — **Status (2026-12-02):** `secp256k1 + ECDSA verify DONE` — `libp2p_crypto_verify_secp256k1` / `libp2p_crypto_verify_ecdsa_p256` (c-libp2p/v2/src/crypto/verify.c, OpenSSL EVP over NID_secp256k1 / NID_X9_62_prime256v1; DER ECDSA over SHA-256, SEC-octet pubkeys) wired into BOTH noise verify paths (`noise_callbacks.c` and the live `transport/noise_v2_bridge.c` — the duplicated-verify trap: patching only the former does nothing for real connections). `KeyType` enum gained SECP256K1=2/ECDSA=3. Verified: **end-to-end vs a secp256k1-identity kubo node** (init --algorithm secp256k1; swarm connect + ping pongs) and OpenSSL self-tests for both curves (valid accepted, corrupted rejected). Peer-id attribution needed no curve math (multihash of the pubkey protobuf, already type-agnostic). Remaining from the original entry: the v1 legacy crypto path stays RSA+Ed25519 (only the legacy dialer uses it), and the OpenSSL-3 EC_KEY deprecation warnings (functional; migrate to EVP_PKEY_fromdata eventually). BoringSSL-build asymmetry note stands for the QUIC config.
- **What Kubo does:** supports RSA, Ed25519, secp256k1, and ECDSA peer identities — c-ipfs now verifies all four on the v2 stack.
- **Files:** `c-libp2p/v2/src/crypto/verify.c`, `c-libp2p/v2/src/conn/noise_callbacks.c`, `transport/noise_v2_bridge.c`, `c-libp2p/include/libp2p/crypto/key.h`
- **Complexity:** Medium (done)

### 23. Multiaddr Binary Spec-Compliance (varint code field + length prefixes)
- **Priority: P1** (recorded 2026-11-30). **Status (2026-11-30):** `done` — c-multiaddr `4304ad7` makes the binary encoding spec-compliant:
  - Protocol code is now emitted as a **proper varint** (`append_code_varint_hex`); identical bytes for codes <128, correct multi-byte varint for ≥128. Decoder varint-decodes the code and branches on size (marker / variable / fixed), with a length guard.
  - p2p peer-id length prefix fixed to `varint(byte_len)` (was a hex-char count via a buggy always-`0x80` varint); string-protocol (`dns*`) length prefix fixed too.
  - Canonical codes corrected: `udp` 17→273, `ipfs`/`p2p` 42→421, `quic-v1` 465→461; `webtransport` (465) added; `onion` size 10→96.
  - Verified: golden-vector test `test_varint_code_bytes` (all 11 c-multiaddr tests pass) and the c-ipfs relay e2e still green.
  - Cosmetic-only remaining: `bytes_to_string` renders a trailing `/` and renders code 421 as `/ipfs/` (both `ipfs` and `p2p` are 421; ipfs is first in the table) — the binary is correct either way.
- **Files:** `c-multiaddr/protoutils.c`, `c-multiaddr/protocols.c`, `c-multiaddr/test_multiaddr.h`
- **Complexity:** Medium-High — DONE

### 24. DCUtR — Direct Connection Upgrade through Relay (hole punching)
- **Priority: P1** (recorded 2026-11-30). **Status: COMPLETE 2026-12-03** — real-NAT verification (kubo↔c-ipfs over public droplets, morning) AND the connection-lifecycle remnant closed (evening): the punch dial now uses `ipfs_v2_dial_fresh()` (bypasses the session cache — a cached session for the peer is the RELAYED connection being upgraded away from, and `dial_cached` would silently "reuse" it), the new direct session replaces the cached entry, and superseded sessions are shut down on BOTH registries (dialer cache via goaway in `dial_fresh`; inbound listener via `ipfs_v2_listen_session_take()` + goaway). On dial failure the old session is restored so the relayed path survives. Verified live: c↔c upgrade + `dcutr upgrade: closing superseded session` on the client, no crashes (goaway-only; accept loops own the final release). Earlier same-day: real-NAT chain over DigitalOcean (home-NAT client reserved on the public relay, kubo on a second droplet circuit-dialed, `swarm peers` flipped `/p2p-circuit` → `/ip4/159.26.97.24/...` direct; droplets destroyed). Two-machine LAN c↔c run passed the same morning. `scripts/do-nat-test.sh` + the nightly `nat-dcutr.yml` workflow keep it regression-tested.
- **Wire format** (`p2p/protocol/holepunch/pb/holepunch.proto`, proto2): `HolePunch { required Type type = 1; repeated bytes ObsAddrs = 2; }`, `Type { CONNECT = 100; SYNC = 300; }`, msgio varint-framed. `ObsAddrs` are the sender's own observed reachable multiaddrs (binary), learned via Identify `observedAddr`.
- **Flow (go-libp2p `p2p/protocol/holepunch`, v0.49 — corrected 2026-11-30):** over an existing **relayed** connection, the initiator opens `/libp2p/dcutr` and sends `CONNECT` with its observed addrs; the responder replies `CONNECT` (its observed addrs) and **waits**; the **initiator** then sends `SYNC` (initiator-only — its arrival is the responder's punch trigger and RTT measurement); both sides **simultaneously dial** each other's observed addrs; on success the direct connection replaces the relayed one. (An earlier version of this note had the responder sending SYNC — go never does; c-ipfs's initiator waited for it and deadlocked. Fixed in `core/dcutr.c` together with a stashing frame reader — responders write CONNECT+SYNC... rather CONNECT, and any coalesced frames — safely.)
- **Still to build:**
  - Connection upgrade: once the direct dial succeeds, replace/drop the relayed connection in the swarm (needs connection-lifecycle tracking — relayed vs direct).
  - Real-NAT verification: the auto-trigger fires on relayed connections and the local chain is exercised end-to-end, but kubo only registers `/libp2p/dcutr` when it has a PUBLIC address (go-libp2p `HolePunchAddrs()` filters `manet.IsPublicAddr`) — so kubo<->c-ipfs DCUtR is untestable on localhost/LAN by design. Two-machine procedure: `docs/TESTING_REAL_NAT.md`.
  - Use the peer's real NAT-observed addr (from Identify `observedAddr` #14) rather than the configured listen addrs when behind NAT. **DONE 2026-12-02:** `/ipfs/id/push/1.0.0` is now handled in the v2 accept loop (it was dropped before) — the pushed Identify's field 4 is our address as the peer (e.g. the relay) sees it, recorded in an observed-addr registry (`ipfs_dcutr_note_observed_addr`, 8 entries, oldest-replaced); `dcutr_collect_listen_addrs` leads the CONNECT ObsAddrs with these and falls back to configured listen addrs.
- **Files:** codec `c-libp2p/relay/dcutr.c`; state machine `core/dcutr.c` + handler registration in `core/ipfs_node.c`; trigger in `core/relay.c`/swarm; upgrade in the swarm; observedAddr already in `c-libp2p/v2/src/identify/identify_v2_ipfs.c` (#14).
- **Open follow-up (found 2026-12-03 via nat-triangle forensics):** inbound circuit-**stop** streams (someone dialing US through the relay — arrives as a stream on our OUTBOUND reserve session) do not spawn the client DCUtR auto-trigger; the trigger only fires for outbound circuit dials (relay.c) and relayed inbound TCP on the circuit listener (v2_listen.c). On loopback this is masked twice over: kubo never sends DCUtR CONNECT at all there — identify reveals our direct listen addrs and kubo's autorelay just plain-dials them ("UPGRADED TO DIRECT" without any punch). The nat-triangle assertion now accepts that short-circuit as engagement evidence; the genuine two-network punch stays covered by the droplet nat-dcutr workflow. Work: route inbound stop-accepted streams through the relayed-session path so the trigger (and the responder's identify/observed bookkeeping) engage.
- **Complexity:** codec+handshake DONE; auto-trigger + connection upgrade High

### 25. Nostr over WebSocket (ws/wss) — nostr relay comms — DONE (2026-12-02)
- **Status: done.** ipfs_nostr_relay_publish/query_single implemented on the v2 ws transport (libwebsockets + BoringSSL; new text-frame mode via libp2p_net_ws_stream_set_text — nostr relays reject binary). `nostr publish|manifest|note --relay <ws(s)://...>` publishes and reports the relay's OK/rejection reason. Verified: local stdlib stub relay (frame + OK round-trip) and LIVE against wss://nos.lol (kind-1064 accepted; relay.damus.io answered with a policy rejection — "blocked: files on nostr is dumb" — proving full NIP-01 interop). `nostr sync` still needs the query path wired to a configured relay (query_single exists; sync wiring is the follow-up).
- **Priority: P2** (recorded 2026-11-30, reminder for later). Nostr relays speak JSON messages (`["EVENT",...]`, `["REQ",...]`, `["EOSE",...]`) over WebSocket — so the v2 WS transport that now serves libp2p (`libp2p_net_ws_dial` + the daemon's `/ws` listener) is the natural carrier for wiring c-libnostr's relay client (`c-libnostr/examples/relay_client.c`, `nostr/nostr_client.c`) into the daemon: publish/subscribe gnostr events (NIP-34 git announcements, the helia harness's `gnostr` pubsub bridge) without an external nostr client.
- **To build:**
  - A small nostr-WS client on `libp2p_net_ws_dial`: connect to a relay URL (`ws://host:port`), send/recv JSON text messages. NOTE: nostr uses WS **text** frames; the current v2 WS streams read/write binary frames — lws accepts both on receive, but the write path should use `LWS_WRITE_TEXT` for nostr (add a text-mode flag to the ws stream or a dedicated nostr-ws wrapper).
  - `wss://` (TLS): libwebsockets supports it (`ccinfo.ssl_connection = LCCSCF_USE_SSL` + trust config); needed for all public nostr relays (relay.damus.io etc. are wss-only). No libp2p use for wss, so this is nostr-driven work.
  - Daemon integration: config for nostr relay URLs (the CI already uses `NOSTR_RELAYS`), background subscribe/publish via the existing `nostr/` module.
- **Files:** `c-libp2p/v2/src/net/ws_dial.c` (text-frame flag), new `nostr/nostr_ws.c` or c-libnostr relay-client transport shim, `core/daemon.c` wiring.
- **NIP-34 (git events) is the primary payload:** kind 30617 repo announcements + 30618 maintainer lists, patches (1617) / issues (1621) as the collaboration layer. Pieces already in-tree: `nostr/git.c` (event builders), `scripts/nostr_nip34_pr_patch.sh`, and the helia harness's gnostr bridge (`helia/gnostr-publish.js`, `helia/git-remote-gnostr.js` — clones repos announced on the `gnostr` topic, which the headless relay advertises via its `/git/repo` smart-http endpoint). The ws/wss nostr comms above are what let the DAEMON itself publish/subscribe NIP-34 events instead of relying on external tooling; longer term this is the transport for git-over-nostr repo sync between c-ipfs nodes.
- **Complexity:** Medium (ws plumbing exists; TLS + JSON protocol are the bulk)

### 26. `ipfs get`: online fetch + directory recursion
- **Priority: P1** (recorded 2026-11-30). `ipfs get` builds an OFFLINE node (`cmd/ipfs/get.c` → `ipfs_node_offline_new`), so it cannot fetch remote content at all — only `cat` (via the daemon API) fetches. It also has no directory recursion (`ipfs_exporter_to_file` handles files+chunks only). Found while writing `test_kubo_dag.sh` (Test 2 fetches dir children by CID as a workaround). Fix: route `get` through the API like `cat` does, and add dir-node walking to the exporter.

### 27. HTTP API surface completion
- **Priority: P2** — **Status (2026-12-02): broader than this note claimed** — the dispatch (`core/http_request.c`) now routes: add, block, bootstrap, cat, commands, config, dag, dht (incl. findprovs with real addrs, provide), diag, get, id, key, ls, name, object, pin, repo, resolve, shutdown, stats, swarm, version — plus the gateway paths on both the API port and the dedicated Gateway listener (#18). Added 2026-12-02: `refs` (direct + recursive, identical output to kubo for the same DAG — cross-checked via CAR in test_api_routes.sh), `ping` (kubo JSON-lines shape over the daemon's cached v2 sessions), `routing` (alias of the dht handlers), `dns` (real DNSLink resolution — surfaced and fixed four pre-existing bugs: resolver never tried _dnslink.<domain> when the apex had unrelated TXT records, the ICANN TLD snapshot predates .tech et al, CNAME answer records were misparsed as TXT, and the Err[] table had a missing comma shifting every message; the dns CLI also double-freed and returned inverted exit codes). Gate: test/scripts/test_api_routes.sh (incl. kubo refs cross-check), wired into helia-interop.yml. Added 2026-12-02 (late): `pubsub pub` (signed RPC injected into the daemon hub — reaches every subscriber of the topic), `pubsub ls` and `pubsub peers` (hub snapshots). `pubsub sub` remains CLI-only: the HTTP layer buffers whole responses, so kubo's streaming sub needs chunked-transfer support first. Still missing vs kubo: `files` (MFS), streaming `pubsub sub`.

### 28. CAR import/export (`dag export` / `dag import`) — DONE (2026-12-02)
- **Status: done.** New `car/` module (`car_import.c`, `car_export.c`, `include/ipfs/car/car.h`): CAR v1 streaming import (varint-framed sections, dag-cbor header parse, v2 pragma rejected with a clear message, sha2-256 blocks enforced by blockstore validation) and DFS preorder export with digest dedupe; dag-pb links are parsed from raw block bytes so child codec/version survive. Import writes flatfs + lmdb record via `ipfs_repo_fsrepo_block_write` (merkledag_get consults the datastore first). CLI: `ipfs dag import <file>|-`, `ipfs dag export <cid>` (CAR to stdout). Gates: `test_car_roundtrip`, `test_car_import_rejects_bad_input` (unit), `test/scripts/test_kubo_car.sh` (kubo->c-ipfs and c-ipfs->kubo byte-exact, plus pipe) wired into helia-interop.yml kubo-relay-interop. Four adjacent bugs found and fixed along the way: (1) dag-pb encode sorted links and wrote links before data (merkledag/node.c — scrambled every multi-chunk cat, diverged from kubo bytes; test_merkledag_link_ordering now asserts order preservation); (2) exact-chunk-multiple files never finalized the root node (importer/importer.c — root never stored, garbage CID printed); (3) NodeLink decode stripped 2 bytes blindly and lost the child codec (merkledag/node.c — NodeLink now carries version+codec, encode emits v1 CID bytes for v1 children); (4) cat of CIDv1/raw content was broken three ways (exporter.c — top-level raw cat, multihash-prefixed link hashes in merkledag_get, codec-aware child emission instead of unixfs content-sniffing). Remaining: CAR v2 read support, dag-cbor link traversal on export.

### 29. WebTransport transport
- **Plan:** docs/PLAN_LONGTAIL.md #6. **Priority: P3** (recorded 2026-11-30). kubo 0.43 ships `/webtransport` (QUIC+HTTP/3); browsers prefer it over WS. Untracked until now; lsquic does not provide the HTTP/3 layer, so this is a larger lift than WS was. Revisit after WS dial rewrite (#16).

### 30. mDNS / local network discovery — DONE (2026-12-02)
- **Status: done.** New `c-libp2p/v2/src/net/mdns.c`: DNS-SD responder+querier on 224.0.0.251:5353 speaking BOTH the modern libp2p mDNS spec (`_p2p._udp.local`, TXT `dnsaddr=` multiaddr entries — what kubo 0.43 emits) and the legacy `_ipfs-discovery._udp.local` form (instance=peer id, SRV+A). Startup probe schedule (0/1/3/9/30s then 60s), RFC 6762 1s response rate limit, compression-pointer-aware parser, VPN-aware interface selection (skips point-to-point ifaces for A records). Daemon wiring: `core/mdns_discovery.c` starts it when `Discovery.MDNS.Enabled` (kubo-compatible default true; the config JSON value is now actually parsed in fs_repo_open_config); discovered peers are dialed via `ipfs_v2_dial_cached` (session-cached). Isolation-sensitive tests (dht_chain, public_fetch) pin Enabled=false. Gate: `test/scripts/test_mdns.sh` — zero-config c-ipfs<->c-ipfs connect + kubo<->c-ipfs discovery, wired into helia-interop.yml. Cross-machine verified (2026-12-02, .74<->.75 LAN): mutual discovery + connect, and the #32 signed record validated cross-machine via the helia compat suite (7/7). Hardening from that run: multicast pinned to a non-p2p interface (VPN default routes break sends), TTL 255, and socket-reopen self-heal — an idle Mac's Wi-Fi doze leaves the UDP pcb's cached route dead (EHOSTUNREACH on every send while fresh sockets work); the mDNS thread now reopens its socket on send failure.

### 31. UnixFS produce-side DAG parity — DONE (2026-12-02)
- **Status: done.** `ipfs add` produces byte-identical CIDs to kubo 0.43 for every case in test_cid_parity.sh with STRICT_PARITY=1: single-block, the 256KiB boundary, multi-chunk (256KiB+1, 1MiB+1), and nested directories. The byte-level diff against kubo roots drove four fixes: (1) PBLink Tsize must be the child's EXACT dag-pb serialized size, not the c-ipfs blockstore envelope size (new ipfs_import_exact_node_size); (2) dag-pb wire order is Links(field 2) first in list order, then Data(field 1) — verified empirically, the morning's data-first reading was wrong; (3) a file of exactly one full chunk collapses to the chunk node itself (kubo emits no wrapper); (4) directory entries are added in lexicographic name order and dir-link Tsize is the child's CUMULATIVE subtree size. The long-disabled test_import_large_file is re-enabled pinned to the kubo CID (QmbMecmXESf96ZNry7hRuzaRkEBhjqXpoYfPCwgFzVGDzB for the 1MB 0x00..0x0f pattern). Gate: test_cid_parity.sh is strict-by-default now. Remaining nuance: HAMT sharding for >1000-entry dirs is unimplemented (basic dirs match; huge dirs will diverge when kubo shards).

### 32. Identify: signed peer record (c-libp2p)
- **Priority: P2** (recorded 2026-11-30). Our identify pushes carry no signed peer record — Helia logs `did not send a signed peer record` on every connect. go/js libp2p use the signed envelope to authenticate announced addrs; without it our addrs are treated as unverified (affects DCUtR addr selection and AutoNAT trust on stricter peers). Fix in `c-libp2p/v2/src/identify/`: build the libp2p envelope (payload type `libp2p-peer-record`, protobuf PeerRecord with seq + addrs) signed with the identity key, attach to identify/id-push.

### 33. TLS 1.3 security transport `/tls/1.0.0` (c-libp2p, optional)
- **Plan:** docs/PLAN_LONGTAIL.md #5. **Priority: P3** (recorded 2026-11-30). go/js libp2p propose TLS before noise; we answer `na` and peers fall back to noise (works everywhere today — observed in the WS interop trace). Implementing TLS (BoringSSL is already in-tree for QUIC) would match modern peer preference and unlock TLS-only peers. Not blocking any known interop.

---

### 38. c-ipfs AS a nostr relay (NIP-01 server) — the hybrid's server half
- **Status: phase (a) DONE 2026-12-02.** Event store (`nostr/store.c`, JSONL + in-memory index, full NIP-01 validation: jsmn parse + canonical id recompute + schnorr verify — self-contained, no c-libnostr JSON feature needed) shared per-node via `ipfs_node_nostr_store()`. NIP-01 server (`core/nostr_relay.c`): ws listener (c-libp2p v2, new listener-side TEXT frame mode), `Nostr.Relay.Enabled`/`Port` config (default off/7777), EVENT→OK(true/duplicate:/invalid:), REQ→EVENT…+EOSE with ids/authors/kinds/since/until/limit filters, CLOSE accepted. Whitespace-tolerant field extraction (real clients send `"id": "…"`). Gates: `test_nostr_store` unit + `test/scripts/test_nostr_relay.sh` (live daemon, python NIP-01 client). Remaining phases: (b) gossipsub bridge (shared with #37b), (c) NIP-42 auth + NIP-11 relay-info, (d) rbsr sync/federation; live-subscription push + #e/#p tag filters also open.
- **Original design (2026-12-02, user question).** Serve NIP-01 to external nostr clients over ws/wss with events verified by schnorr and persisted locally. Combined with #37's bridge this makes c-ipfs a full hybrid relay: nostr clients <-> c-ipfs <-> libp2p mesh <-> upstream wss relays, with IPFS as the content layer underneath (kind-1064/39078 events resolve to real, servable CIDs).

### 49. gnostr-pool FFI replacement gate (downstream-driven goal, 2026-12-04)
- **Priority: P1 — a real consumer is blocked on this.** The gnostr-pool review (its master @1ab5f41) assessed c-ipfs v0.1.50 as a kubo-FFI replacement and said NO — for concrete, bind-level reasons. Its binding surface (gnostr-pool src/lib.rs:34-186) is the contract; the pool's ENTIRE transport (shares, templates, heartbeats, hashrate attestations, BFT time) rides GossipSub through it. **Replacement gate (verbatim from the review): pubsub FFI + /api/v0/pubsub HTTP + start_api/start_gateway + run_command_on_node.**
- **What we have vs need** (double-verified 2026-12-04 — the pool side re-checked our corrections against the tree; this is the agreed-precise picture):
  - **Pubsub FFI (the disqualifier):** ffi/ffi.c exports ZERO pubsub symbols (publish/subscribe/next/unsubscribe/peers/ls all bound by the pool). In-tree: gossipsub 1.1 codec (wire-correct per the audit) + the mini-hub.
  - **HTTP pubsub is PARTIAL, not absent:** core/http_request.c:2181-2186 already routes `pubsub pub` / `pubsub ls` / `pubsub peers` (handlers 1316-1373, #27/#17). Missing: **`pubsub sub`** — the long-lived streaming NDJSON subscription that src/pubsub.rs:32 and the dashboard's same-origin `/api/v0/pubsub/sub` consume — and `pub` takes two POSITIONAL args, not kubo's `?arg=<topic>` + raw-body shape (request-shape compat must be fixed before the pool can reuse it). Rest of the HTTP surface: ~40 commands at http_request.c:2091-2195 (id, version, block/cat/get/add, dag get/put, ls, pin add/ls/rm, swarm connect/peers/addrs, dht get/put/findpeer/findprovs, stats ×4, repo gc/version, refs, ping, dns, resolve, key list, config show, shutdown…).
  - **Gossipsub mesh (the deep gap behind the FFI one):** core/pubsub.c:123-200 is a FORWARDING hub — registers topic subscriptions from inbound meshsub streams, forwards verified publishes verbatim to other subscribers. Its own header: "Full mesh management (heartbeat/scoring) is #17b; this is the forwarding core." No GRAFT/PRUNE mesh maintenance, no scoring, no gossip-driven fetch (IHAVE/IWANT). The pool mesh is many-to-many gossip with per-topic scoring expectations — publishes propagate between a daemon's direct clients today, but the mesh layer is #17b-open.
  - **run_command_on_node:** absent — the `commands` route returns the command-TREE listing, not execution; no generic in-process dispatch exists.
  - **start_api / start_gateway / add_static / set_auth_token:** absent from the FFI; the daemon's HTTP listener exists but is not startable on an in-process node handle — the orchestrator's whole model is N in-process nodes, each with a loopback CoreAPI.
  - **Also still missing (first-pass list stands):** init_repo_networked / init_repo_with_config, node_api_addrs, add_crate_redirect, dag put/get FFI wrappers, pin add/rm/ls FFI wrappers, watch_path, extended git (fetch_all/blame/log/tags), nostr relay client (the #25 ws client maps directly).
- **Phases (pool-side ordering, adopted 2026-12-04 — 1,2,4,5 are surface work; 3 carries the design weight; each phase gates on a probe linked against BOTH FFIs, kubo as control):**
  1. **Pubsub FFI surface** — **DONE 2026-12-04**: `ipfs_ffi_pubsub_publish/subscribe/next/unsubscribe/peers/ls` in ffi/ffi.c on the new in-process subscription layer (core/pubsub.c: per-topic bounded queues, fed by BOTH verified inbound mesh publishes and local hub publishes — kubo's local-delivery semantics; peers/ls emit kubo's `{"Strings":[…]}` shape). Also landed for the contract: `ipfs_ffi_free_buffer`, `ipfs_ffi_init_repo_networked`, `ipfs_ffi_init_repo_with_config` (Addresses.API/Gateway/Swarm + Bootstrap overrides via textual config surgery — the config WRITER is not round-trip safe, noted), `ipfs_ffi_node_api_addrs`, and **online `node_start` now spawns the swarm listener** (embedder nodes were undialable without it — the daemon spawned it separately). node_stop on ONLINE nodes deregisters but deliberately leaks (detached listener thread has no shutdown signaling — process-lifetime model like the daemon; real shutdown is phase 5's). Gate: test/scripts/test_ffi_pubsub.sh — a C probe linking only the FFI boots TWO in-process nodes with per-node config overrides, connects them, and round-trips a publish→next with from-peer, verifies kubo-shaped ls/peers, and unsubscribe-stops-delivery. Cross-node MESH propagation of FFI subscribes (announce over meshsub streams) is phase 3's; phase-1 delivery is node-local + the existing hub forwarding.
  2. **pubsub sub streaming + kubo-shaped pub** (~1 day): `/api/v0/pubsub/sub` as long-lived chunked NDJSON; `pub` accepts kubo's `?arg=<topic>` + raw body (keep the positional form as a compat alias). Gate: the pool dashboard's exact same-origin calls replayed with curl + a browser EventSource/fetch reader.
  3. **#17b mesh management** (~3-4 days, the real design work): GRAFT/PRUNE mesh maintenance, heartbeats, per-topic scoring, IHAVE/IWANT gossip-driven fetch on the forwarding hub — the pool mesh is many-to-many with scoring expectations. Gate: 3+ node mesh (mixed with kubo) converges, partitions heal via graft, scored peers propagate; kubo-interop pubsub gate extended to multi-topic.
  4. **run_command_on_node / run_command_line** (~1 day): generic in-process dispatch through the verb registry (not the tree listing). Gate: the orchestrator's command list runs against an in-process node.
  5. **start_api / start_gateway on an FFI node handle** (~1-2 days) + remainder: embeddable listener startup mirroring kubo_node_start_* (N in-process nodes, each with loopback CoreAPI); set_auth_token/add_crate_redirect/watch_path/extended git/nostr relay client as thin wrappers over in-tree machinery (#25 ws client, exporter walk).
  6. **Differential CI gate**: generated harness linking gnostr-pool's src/lib.rs binding list against libipfs with the pool's argument shapes, kubo FFI as control (the binary-swap pattern from #45).
- **Swap anchors from the pool side (2026-12-04, verified against its tree):**
  - **The binding contract is exactly `src/lib.rs:34-186`** — that extern block is the complete symbol list the phase-6 differential harness must link against libipfs; nothing outside it is used.
  - **The swap point is `build.rs`**: today it compiles the kubo `ipfs/ffi` via `go build -buildmode=c-archive` and links `kubo_ffi` statically. The swap = emit a libipfs link instead; the Rust side is then a mechanical `kubo_*` → `ipfs_*` rename IF the FFI mirrors 1:1 (phases 1/4/5 must keep signatures byte-compatible, not just behavior). Implication for us: ship a STATIC libipfs archive artifact suitable for c-archive-style linking (today's build produces shared dylibs + the monolithic binary).
  - **Security requirement for phase 5 (hard rule, their AGENTS.md):** `Node::start_api` exposes the WRITABLE CoreAPI and must bind LOOPBACK ONLY — our `start_api` on an FFI node handle needs the same multiaddr-driven binding semantics as `kubo_node_start_api`, or an embedder's dashboard node becomes a writable-API exposure risk. Gate: start_api with a non-loopback multiaddr must refuse (or require an explicit unsafe flag), and the default binds 127.0.0.1.
  - **Re-evaluation trigger:** the pool re-runs its replacement evaluation when phases 1–3 land — pubsub FFI + sub streaming + mesh management flip the verdict; phases 4–5 are needed for the full stack, but the mesh IS the pool.
- **Sequencing note:** this jumps the queue ahead of #46/#41 once the in-flight kad/IPNS remainder lands — a downstream consumer with a concrete gate outranks speculative features. The review's closing line is the target: "worth re-checking once c-ipfs's matrix flips daemon-api-cli and pubsub to done."


### 48. Code-read compliance audit (docs/protocol-compliance-audit.md, M1, 2026-12-03)
- **Priority: P1 triage.** A from-the-code audit (no docs consulted) landed from the M1 as `docs/protocol-compliance-audit.md`. Its "wire-correct" list confirms noise/yamux/identify/ping/kad-types/relay-v2/DCUtR-types/autonat/gossipsub-1.1/unixfs. **Governing rule (user decision 2026-12-03): the goal is COMPATIBLE code — the kubo implementation is the source of truth on the wire. Deviations from a formal spec are NOTED here, not "fixed" — code changes only when kubo-compatibility demonstrably breaks (a failing interop gate), and where spec text and go behavior differ, go wins (e.g. DCUtR: go's responder sends no SYNC, so ours is correct as-is despite the spec text). Internal-only formats stay free (documented); extensions stay additive; never squat on spec field numbers or protocol ids (the IPNS 7/8/9 squat silently broke cross-reads both directions — a compatibility break, which is why #48.1 was fixed). The audit is advisory: every item below is a note unless a gate proves breakage.** Its findings, mapped accordingly:
  1. **IPNS record layout (P0-candidate, VERIFY FIRST):** `namesys/pb.c` writes field 7=data, 8=pubkey; the spec is 7=pubKey, 8=signatureV2, 9=data — and signing is v1-only (`ipns-signature:` over value||validity||validityType, stored AS data). kubo interop tests pass today (kubo still reads v1 fields), but any v2-only reader rejects our records and we ignore signatureV2 on ingest. Fix: emit spec field numbers with signatureV2 (keep v1 fields for compat), verify both on ingest. Gate: kubo `name resolve` of our record + our resolve of a kubo v2-only record. **Status 2026-12-03: publisher/encoder ALIGNED** — spec field numbers (7=pubKey protobuf, 8=signatureV2 over `"ipns-signature:"||data`, 9=data as a CBOR map {Value,Validity,ValidityType,Sequence} via the fixed dag-cbor encoder), dual signatures (v1 unprefixed + v2), decoder reads BOTH layouts (legacy detection: field-7 starting `/` = old data, field-8 starting 0x08 = old pubkey); verify.c parses both and prefers signatureV2. Self round-trip green. **Remaining:** (a) ~~resolver rejects ed25519 spec records~~ **DONE 2026-12-03 late**: key-from-name landed in BOTH verify paths (resolver + pubsub callback): when a record has no embedded pubkey and the name's multihash is identity (0x00), the name payload IS the libp2p pubkey protobuf — installed via `ipfs_namesys_verify_entry_set_pubkey`, name-binding by construction. En route, THREE deeper wire bugs were found and fixed: **(i) c-libp2p base58 decode corrupted every leading-'1' input** (right-aligned value never compacted; decode_size overestimate → shifted bytes, truncated tail — every ed25519 "12D3Koo…" id); **(ii) the kad message protobuf used wrong field numbers** (key=2/record=3/peers=8,9 vs go's key=8/record=9/closestPeers=10/providerPeers=11 — kubo dropped our queries at unmarshal; every prior DHT "interop" was c↔c self-consistent); **(iii) the Record submessage emitted author(3)/signature(4)** which go defines as deprecated-expiration/nothing (dropped from the wire; IPNS signatures live inside the value). Also: resolver now uses kubo's string routing key "/ipns/<b58>" for DHT GET_VALUE + local store (publisher stores/announces under it too, author = peer-id multihash), and online_get_value falls back to asking connected+v2-session peers directly when a key has no PROVIDERS (the IPNS case). Gate: test_kubo_ipns_pubsub.sh passes with signature+name-binding verification against kubo's live record. **(b) kad exchange state (2026-12-04, after the reply-leg hunt):** THREE more root causes found and fixed — (i) the kad GET_VALUE server read the FILESTORE while PUT_VALUE wrote the DATASTORE (every record lookup missed; now datastore-first, filestore fallback); (ii) our server answered a miss with SILENCE where kubo always replies (closerPeers, no record) — a silent server hangs the requester; we now reply on miss; (iii) the IPNS routing key is NOT "/ipns/<b58>" — kubo 0.43 canonicalizes to **"/ipns/b"+base32lower-nopad(multihash)** (observed live in kubo's dht=debug "putting value" line); `ipfs_namesys_routing_key()` builds it and both resolver + publisher use it. **C↔C kad IPNS resolution is GREEN end-to-end** (record fetched over the DHT, verified, resolved). Remaining for the kubo leg (2026-12-04 state): our GET_VALUE is verified correct THROUGH the wire against kubo — fresh dial to the right addr, multistream + noise + yamux negotiated, stream-level /multistream + /ipfs/kad/1.0.0 accepted (echoes read), the 74-byte canonical-key message written with correct msgio framing (identical framing to bitswap, which kubo answers) — yet kubo's kad-dht never logs an inbound message (GOLOG dht=debug shows only its own maintenance), and no reply ever comes. Our client is exonerated at every observable layer; the next probe is go-side (kad-dht message_manager at trace, or tcpdump the loopback) — best done on the M1/DO rigs. Robustness landed en route: dht_v2_send_receive now retries cached→fresh across ALL stored addrs (the peerstore prepends learned addrs and an ephemeral connection addr had starved the real listen addr), and the ask loop skips self + placeholder ids with length-checked compares. Kubo-side testing requires `--routing=dhtserver` (client mode refuses kad streams with "na"). Our server now also matches kubo's always-reply behavior (and the C↔C gate caught stale pre-canonical-key records answering closerPeers-only — republish after upgrading).
  2. **Bitswap 1.2.0 partial:** no `want_type` branching (BLOCK vs HAVE), `DONT_HAVE` never emitted, no `/ipfs/bitswap/1.0.0`/`1.1.0` fallback ids. Have-type wants from kubo are queued as block wants (wasteful but functional). Fix with the #47 robustness pass.
  3. **Kad ADD_PROVIDER signatures unverified** (`//TODO` in dht_protocol.c) — accept-and-store today; verify per spec (provider record signed by the provider key).
  4. **DCUtR exchange asymmetry:** our responder never sends SYNC (spec: mutual SYNC; the initiator's SYNC is the punch trigger). Interop works with kubo/go (their initiator tolerates), but a spec-exact peer initiating TO us would wait. Small fix in core/dcutr.c responder.
  5. **Advertised-vs-served:** `/nostr/1.0.0` + journalio served but unadvertised; legacy identify advertises a stale set + agent `c-ipfs/1.0` (not the live path — cleanup); agent string on the live path is `c-ipfs/0.1.0` (should track VERSION).
  6. **Absent (known/tracked):** `/tls/1.0.0` (#33), meshsub 1.2/IDONTWANT, `/ipfs/lan/kad/1.0.0`, Ed25519 identity generation (RSA-only; verify accepts Ed25519), secio/mplex only on the legacy vector.


### 47. Bitswap-over-relay fetch robustness (kubo_dag Test 3 flake)
- **Priority: P1** (recorded 2026-12-03 during the Test 4 hunt). `test_kubo_dag.sh` Test 3 (1 MiB chunked cat from kubo through the swarm) fails intermittently — instant-empty cats (rc 0, 0 bytes, empty stderr) on some runs, "Unable to send Bitswap message … over any address class" on others; passes on a warm session (manual cats against the same repos succeed). Bisected: NOT a regression from the day's exporter/bitswap changes (fails on base). Two distinct defects to chase: (a) the cached v2 session goes stale (kubo idles it out) and the first send after discovers it — a drop-and-redial retry via `ipfs_v2_dial_fresh` is now in `bitswap/network.c`, but the silent-empty mode persisted in at least one run, so (b) the cat path likely swallows a mid-walk chunk-fetch failure and returns success with partial/empty output (`ipfs_exporter_cat_node`'s link-walk error propagation + the API cat handler's empty-200 need auditing — an empty 200 for a multi-chunk file should be impossible). Repro: `./test/scripts/test_kubo_dag.sh ./main/ipfs <kubo>` on a cold start; ~50% historical pass rate in CI.

### 46. Issues/comments/notes layer — integrating the ipfs-gh-pages designs (plan, 2026-12-03)
- **Priority: P2, phased after #44 phase 2** (user ask: "make plan to integrate the new features/functionality of ipfs-gh-pages"). Source designs reviewed on the M1: `docs/issues-car.md` (shipped in their app), `docs/brig-ideas.md`, `docs/git-over-ipfs.md`, `js/line-comments.js`, `js/blame.js`, `.githooks/`. Distilled contract recorded under #44; this is the c-ipfs implementation plan. Precedent: git-appraise (review on notes), git-bug (trackers in refs).
- **Interop contract with the browser app** (the point of the exercise): same envelope semantics (`type`/`v`, `ns: issues|review|ci|audit`, `anchors:[CID]`, `(fileCid,line-range)` line comments, signer+sig), same deterministic fork-choice (height, ties→lower tip CID, orphans preserved), same transports (gossipsub tips, IPNS durable pointer, CAR checkpoints, `refs/notes/<owner>/<repo>/index` git bridge). Codec difference: they author **dag-json + Ed25519 (peerId)**, we author **dag-cbor + nostr schnorr (npub)** — bridging rule: RELAY/STORE foreign envelopes verbatim as blocks (CID-preserving = free interop), AUTHOR in our codec, INDEX both (the index only needs anchors+CID+signer, codec-agnostic).
- **Phases (each gated):**
  1. **Note envelope + store** (~1 day): dag-cbor note `{v:1,type:"note",ns,anchors:[CID…],body,line?:{start,end},signer:npub,ts,sig}` signed with the node nostr key (reuse nostr/event.c schnorr sign/verify); notes are ordinary blocks; per-repo anchor index `<repo>/notes/index.jsonl`. Verbs: `c-ipfs note add <cid> [-m …] [--ns …] [--line a-b]`, `c-ipfs note ls <cid>`. Gate: add/verify/ls round-trip + a tampered sig rejected.
  2. **Chronology chain** (~2 days): index-entry `{v:1,type:"index-entry",added:[…],prev,parents?:[…],height,lamport,signer,sig}`; validity (prefix closure, height=prev+1, lamport rule, no-double-add); fork-choice (height, lower-CID); equivocation → `audit`-ns fraud-proof note; two-parent merge entries absorb forks. IPNS durable pointer to the canonical tip. Verbs: `note log`, `note merge <tip>`. Gate: two divergent local chains converge to the same canonical view on both replicas; equivocation detected.
  3. **Transport** (~1 day, mostly wiring): gossipsub topic `notes:<repo>` tip announcements (hub exists); note-set CAR export/import (`dag export/import` exist — post-CIDv1-parity both directions work); nostr carriage as kind-39078-family events over our NIP-01 relay + `/nostr/1.0.0` stream. Gate: two daemons + one relay converge without direct connection; their-app-authored dag-json note relays through us unchanged (CID identical).
  4. **Git-notes bridge** (~1 day): `c-ipfs note bridge <gitrepo>` — write/read the chain tip in `refs/notes/<owner>/<repo>/index` using the native SHA-keyed notes layout (plain `git notes --ref=<ns> show <sha>` reads it); versioned `.githooks/` pre-push/post-merge like theirs; any git host becomes durable transport. Gate: tip round-trips through a bare repo remote; `git notes` CLI reads our note.
  5. **Line comments + blame anchors** (~1-2 days, needs #44 phase 2): `(fileCid, line-range)` immutable coordinates; blame walk over the commit DAG for origin-anchored discussion; rename-aware attribution via tombstone entries `{removed:[],moved:[{from,to}]}` (brig-ideas #3). Gate: comment survives a re-add of the same content; blame follows a rename.
  6. **Surfaces** (later): TUI Notes tab (#43 item 2 pattern); webui unchanged (theirs renders the same data); `make test-all` gains a notes suite.
- **Also imported**: pin-set manifest as a signed chain note + keep-last-N quota (= #44 phase 3, their brig-ideas #2/#5); `type`/`v` on every wire object from day one (already our convention).
- **Explicitly out** (matches their "not adopting" list): encryption at rest for public content (our #44 phase 5 NIP-44 encryption stays a SEPARATE opt-in for private repos), FUSE (already #44 phase 7), reinventing git (we sync/annotate; git stays the VCS).


### 45. Official IPFS WebUI (v4.13.0) against the c-ipfs API — CONNECTS (2026-12-03)
- **Status: core pages work; Files page blocked on MFS.** The user's ask: "install c-ipfs as ipfs and test our impl against the ipfs webui — the webui should know the difference." Setup: `~/bin/ipfs → c-ipfs` symlink (shadows homebrew kubo on PATH); official webui v4.13.0 dist extracted from the release **CAR** (`ipfs dag import` + `ipfs get` via kubo into /tmp — the release ships only a .car now); a 60-line same-origin python proxy (static dist + `/api/v0/*` → `127.0.0.1:5001`) since the webui calls same-origin; daemon on the real `~/.c-ipfs` repo; Chrome Dev driven via kimi-cu with an injected `window.onerror`→beacon hook for ground-truth JS errors.
- **The webui knows the difference:** Status shows `AGENT c-ipfs v0.1.47` (from our `/api/v0/version`), peer id, live peer count, repo size, bw chart.
- **Four real API bugs found by the browser and fixed** (each was invisible to curl-with-default-headers testing):
  1. **`core/api.c` request parser: '?' in HEADER VALUES mangled the path.** The query-string split ran `strchr(path, '?')` across the whole remaining buffer; Chromium's `sec-ch-ua-mobile: ?0` matched, cutting the path into header territory → 404/400 for EVERY browser request while curl sailed through. Fix: terminate the path token at its space FIRST, then look for '?' only inside it. This was THE "Could not connect to the Kubo RPC" blocker.
  2. **`repo/stat` 404** — we only had `stats/repo`; kubo/the webui call `repo/stat`. Added as an alias; `Version` now `"fs-repo@18"` (kubo format).
  3. **`swarm/peers` verbose: missing `Address`** — the webui's rpc-client maps every peer through `multiaddr(t.Addr)` and the peers table keys on addresses; our v2-session entries emitted no/empty addr. Fix: kubo's `Address` array field on every peer + peerstore addr fallback for v2-only sessions (bootstrap peers keep config addrs there).
  4. **`swarm/peers` verbose: `"Latency":""`** — the webui's `yo()` does `/(s|ms)/.exec(latency)[0]`; empty string → exec returns null → `null[0]` TypeError that emptied the whole peers page. Kubo sends `"n/a"`; we do now too.
- **Page matrix (live browser run):** Welcome/connect ✓ · Status ✓ (agent string, peers, 671MiB datastore, bw chart) · Peers ✓ (map + 5 rows with real multiaddrs) · Settings ✓ renders (one non-fatal JS error parsing our config/show shape — `Addresses` section keys differ from kubo) · **Files ✗** — `files/stat`/`files/ls` are MFS, the biggest missing kubo subsystem; page shows "Unable to load this path /" and "MY FILES -1B". Explore/DAG not yet exercised.
- **Gate:** `test/scripts/test_webui_api.sh` replays the browser contract (Chromium header set incl. `?0`, repo/stat fields, verbose peers shape, Latency never empty, query+hostile-header combo) against a throwaway daemon. **Binary-swap differential (user, 2026-12-03):** the gate takes any kubo-compatible binary as `$1` and kubo itself runs as the CI control (`webui-api-differential` job in kubo-interop.yml). The control immediately earned its keep: kubo's real verbose shape has **no top-level `Address`** — identify data is nested (`Identify.Addresses`, plus `ID`/`PublicKey`) — so the endpoint was re-shaped to match kubo exactly (browser re-verified: peers map + table still render). Also learned from the control: kubo treats a gateway-port bind failure as fatal (the gate remaps API+gateway+swarm ports in the throwaway config).
- **Follow-ups:** MFS (`files/*`) is now the top webui-visible gap; `config/show` shape parity (Addresses section) for the Settings sub-panels; `key/list` for the IPNS names UI; webui dist could be served BY c-ipfs itself later (gateway + `/ipfs/<webui-cid>` — the CAR is already importable). **Bugs found by this workstream:** (a) `dht/get`+`dht/provide` freed an uninitialized `cid` on decode failure — one malformed key aborted the daemon (FIXED, gate leg: "daemon survives malformed dht keys"); (b) `c-ipfs get <cid> -o dir` wrote to a file literally named "-o" (arg scan took argv[hash+2] as the outfile) and directory roots exported 0 bytes — FIXED: proper -o/--output parsing + new recursive `ipfs_exporter_get_path` (raw leaves straight from the blockstore — the dag-pb fetch path burned seconds of provider-discovery timeout per raw file; 7+min → 2.3s for the 419-block webui CAR, extraction now byte-identical to kubo's, `make webui-test` is c-ipfs-native with kubo only as fallback). Red herring worth remembering: with any daemon on :5001, CLI reads delegate to the DAEMON's repo regardless of IPFS_PATH (kubo-compatible behavior) — a carrepo test against a live foreign daemon looks like "import lost my blocks"; (c) a daemon SIGSEGV in `ipfs_name_resolve` (memcmp on NULL, crash report 2026-12-03 14:00) and a worker-thread SIGABRT under network churn remain open — daemon stability under real-network peer churn needs a dedicated pass. **CIDv1 storage parity (fixed same day):** CIDv0 decodes carry the bare 32-byte digest in `cid->hash` but CIDv1 decodes carry the full 34-byte multihash, and the blockstore keyed verbatim — every v1-string block lookup missed (`block get bafy…` found nothing that `Qm…` found; likely the kubo-relay CI "Test 4: DAG-CBOR (CIDv1)" failure). Fixed at the storage boundary: `blockstore_key_bytes` + `ipfs_block_validate` strip the canonical sha2-256 multihash form (34B, `12 20` prefix); already-bare keys pass through. The nat-triangle "auto-trigger never fired" CI failure was a test race, not a code regression: on loopback the dialer's own DCUtR lands inside the auto-trigger's 300ms settle window and the #24 supersede closes the relayed session before the trigger's stream opens — the assertion now also accepts responder-path engagement evidence.


### 44. Versioned sync layer (brig-inspired ideas)
- **Priority: P3 → scheduled** (recorded 2026-12-03, user pointer to `../brig`; detailed plan requested same day).

**Data model**
- **Tree** = plain unixfs directory (exists; empty dirs already representable as childless dir nodes).
- **Commit** = dag-cbor node (`ipld/dag_cbor.c` exists): `{"v":1, "tree":<CID>, "parents":[<CID>...], "message":str, "ts":int, "author":{"npub":str}}`. Commit CID is content-addressed; history is the parent walk.
- **Branch head** = IPNS record: one key per tracked folder (v1: the node identity key + `/sync/<path-hash>` label; v2: dedicated keys via a `key` verb). Publishing rides the existing async IPNS path (#11/#17c).
- **State** = `<repo>/sync/<path-hash>.json`: `{dir, branch, last_commit, last_tree}` (jsmn-parsed, like tui.conf).

**Phases (each gated)**
1. **Watch-mode auto-sync** — **DONE 2026-12-03** (b13cc2d): `c-ipfs sync <dir>` (alias `watch`) — portable mtime/size scan, debounced, `add -r` (honors .ipfsignore) → pin → IPNS publish (daemon API when up, local record otherwise); per-dir flock (multi-instance specifics below). Gate: test_sync.sh.
2. **Commit DAG** — **DONE 2026-12-03**: `c-ipfs commit <dir> -m msg` (import → dag-cbor commit `{v:1, tree:link, parents:[link…], message, ts, author:{pubkey hex — bech32 npub is a follow-up}}` → stored as a CIDv1 dag-cbor block → IPNS head at the COMMIT cid), `c-ipfs log <dir|cid|/ipns/…>` (parent walk, oneline), `c-ipfs checkout <cid|/ipns/…> <dir>` (recursive export via `ipfs_exporter_get_path`). State: `<repo>/sync/<dirhash>.json` extended with `last_commit` (watch-compatible). Fast-forward only; divergent heads = the fork-choice import above (future). Offline `/ipns/` resolution needs a daemon (namesys offline-resolve gap, recorded). Gate: test_commit.sh (8 checks). Bugs found+fixed en route: **dag_cbor.c `encode_uint_major` emitted width-24 headers for ALL values ≥24** (2/4/8-byte payloads followed a 1-byte header — corrupt CBOR for any int/length > 255; the commit `ts` exposed it); `ipfs_blockstore_get` sized a stack VLA from a missing file's `(size_t)-1` (stack smash on any miss) and my first fix freed the buffer before decode (use-after-free); `ipfs_repo_get_directory` returns argv/getenv storage — `free(repo_dir)` is always a bad free (commit.c had 9); CIDv1 string rendering needs the FULL multihash in `cid->hash` (both directions).
3. **Quota'd version cache** — **DONE 2026-12-04**: `commit` pins each tree (recursive) and rotates `<state>.versions` (newest-first `commit tree` lines); trees past `--keep N` (default 20) are unpinned. Trees, not commits, are pinned so parent links don't retain old history. Gate: test_commit.sh (5 commits with --keep 3 → exactly 3 pinned trees via pin/ls, older two unpinned). Sync.KeepVersions config plumbing remains a follow-up (flag-only today).
4. **Three-way merge** (the brig smarts — moved files, empty dirs; ~2-3 days): tree-diff by CID equality (free content addressing!), rename detection by subtree CID match, conflict = both entries kept with `.conflict-<npub>` suffix + loud log. Gate: two divergent branches with a moved file merge cleanly.
5. **Encrypted repos** (~2-3 days): per-file AES-256-GCM content key; keys wrapped to recipient npubs via NIP-44 (c-libnostr); wrapped-key table in the commit node; ciphertext chunks through the normal unixfs chunker. Access list = npubs on the commit. Gate: two local identities, one encrypts, other reads, third fails.
6. **NIP-05 identity** (~0.5 day): `alice@host` → npub lookup (c-libnostr nip05) for share lists + `log` author display.
7. **FUSE mount** (~3+ days, also closes the kubo `ipfs mount` gap): read-only mount of the head tree (macFUSE/Linux); write-through-to-commit later.

**Files**: new `sync/` module (`watch.c commit.c merge.c crypt.c`) + verbs in `cmd/ipfs/verbs.c` + `include/ipfs/sync/`; TUI `--repo` viewer (item 7) renders the commit log later. Order: 1→2→3 (useful standalone), then 4/5 in either order, 6 anytime, 7 last.

**Multi-instance specifics (decided 2026-12-03, user ask: "multiple ipfs watch — diff ports? different repos?"):**
- **Ports: none.** `watch` runs offline (no swarm listener, no API); when a daemon is up it publishes through the daemon's API, else it writes the IPNS record locally. N watches need zero port configuration. (Multiple *daemons* still need distinct repos + config ports, unchanged.)
- **Repos: one repo, N watches is the supported shape.** Adds are content-addressed (same block twice = idempotent put); the LMDB datastore serializes writers across processes; the flatfs blockstore is file-per-block. Distinct repos per watch also works but shares nothing.
- **One watch per directory, enforced:** `<repo>/sync/<dirhash>.json.lock` flock (kernel-released on death, no stale locks); a second watch on the same dir exits loudly. Verified live: same-dir refused, different-dir watches + publishes independently.
- **The v1 caveat that makes per-dir keys phase-2-critical:** every watch publishes with the NODE IDENTITY key, so two watches on one repo overwrite EACH OTHER's IPNS name on every change (last write wins; the data is all pinned regardless). Rule until per-dir keys land: one repo = one *usefully-named* watch. Phase 2's `key` verb gives each watched dir its own signing key (`<repo>/keys/watch-<dirhash>`) → distinct stable names per dir → true multi-watch.

**Design imports from ../ipfs-gh-pages (reviewed 2026-12-03, user pointer — `docs/issues-car.md` + `docs/brig-ideas.md` on the M1):**
- **Deterministic fork-choice for phase 2/4** (better than "reject divergent heads"): canonical chain = highest height, ties → lower tip CID; losing chains persist as orphans (never destructive); cross-fork absorb = a two-parent **merge entry** `{parents:[ours, theirs]}`. Determinism proof is content-only (height+CID), matching our dag-cbor commit design. Adopt for the commit DAG's head resolution instead of loud rejection once merges land.
- **Issues/comments layer (future item, their "issues-car")**: signed notes `{type,v,ns:issues|review|ci,anchors:[cid],signer,sig}` — annotate any CID without mutating the code DAG (the git-notes contract); line comments are `(fileCid, line-range)` — immutable coordinates; blame-anchored discussion rides line history. Transport: gossipsub tips + IPNS durable pointer + CAR checkpoints + a **git-notes bridge** (pre-push hook writes the chain tip into `refs/notes/<owner>/<repo>/index` in native SHA-keyed layout — GitHub stores/serves notes refs faithfully = free durable transport; `git notes --ref=<ns> show <sha>` reads it). Maps 1:1 onto rails we already have: dag-cbor + our NIP-01 relay/gossipsub bridge + IPNS + the helia relay's git endpoint. Natural fit: sign with the node nostr key, carry as nostr events.
- **brig-ideas refinements**: tombstone releases `{removed:[], moved:[{from,to}]}` complete tree history AND give rename-aware blame (feeds phase 4 — complements CID-equality rename detection); pin-set manifest as a signed chain note + keep-last-N quota (= phase 3, validated); every wire object carries `type`/`v` from day one (our commit node already does).

### 43. TUI v2 — responsive node supervisor (design recorded 2026-12-03, user design note)
- **Priority: P2.** Direction from the user's design note: take layout/UX inspiration from the **IPFS WebUI** (kubo's dashboard), keep **kubo alignment** (same terminology + API field names — RepoSize/NumObjects, Peers[].Addr/Peer, stats/bw shapes — so panels mean what kubo users expect), make the layout **terminal-responsive** (detect dimensions, adapt like a responsive web page), and adopt an **iOS-style master/detail** navigation. Widget/pattern reference: **ratatui's demo** (fetched + reviewed 2026-12-03): constraint-based layout (Length/Min/Percentage splits recomputed per frame — the responsive mechanism), Tabs with h/l navigation, StatefulList with j/k selection + "> " highlight (the master list), Sparkline/LineGauge/Gauge/BarChart/Chart-with-braille-canvas widgets, styled Tables, resize events handled live in the poll loop.
- **Phases:**
  1. **Responsive layout** in tui.c: compute tuibox boxes from `u.ws` each frame. Breakpoints: ≥140 cols → three-column dashboard (bw+sparkline | peers table | repo/dht/nostr cards); 100-139 → two-column; <100 → single stacked column (today's layout). Handle SIGWINCH/live resize per frame (tuibox already re-reads winsize).
  2. **Master/detail**: tab bar (Dashboard | Peers | PubSub | Nostr | Node); Peers tab = StatefulList-style selectable table (j/k/enter) → detail pane (addrs, direction, muxer, session age, per-peer bw once metered); PubSub tab = topics list → messages; Nostr tab = relay store counts/kinds → recent events. Maps to the WebUI's pages; detail data mostly exists via #42 endpoints.
  3. **async.h + curl_multi refresh**: per-endpoint coroutines, all fetches in flight, incremental panel updates, instant key response (async/async.h is in-tree; prerequisite: non-blocking HTTP via curl_multi on the same poll loop as tuibox input).
  4. **Lifecycle keys** (TUI as node supervisor, user-approved 2026-12-03): `s` start daemon (fork/exec + await-ready coroutine), `x` stop (confirm; API shutdown or child reap), auto-detect external daemon death via the existing probe chain; quit leaves a running daemon alone. State machine maps 1:1 onto async.h await/yield.
  5. **Widgets**: braille sparkline for bw (tuibox can draw unicode blocks; a ratatui-style NINE_LEVELS bar set), gauge for repo vs StorageMax, styled peer table rows (direction color).
- **Known bug to fix en route:** the v0.1.47 TUI died with `Trace/BPT trap: 5` after prolonged daemon kill/restart cycling (observed 2026-12-03; frozen frame also showed a live `/record/…` IPNS pubsub topic — hub working). Repro attempt + fix before phase 2.
- **Also:** TUI screenshots for the README live in `../gh-screenshots` (VHS tape tooling) — add a `c-ipfs-tui.tape` once phase 1 lands.
- **Design notes (2026-12-03, user; decisions by agent under granted authority):**
  6. **Admin panel + nostr sign-in** — `c-ipfs tui --nsec <nsec-or-hex>`: accept BOTH bech32 `nsec1…` and 64-hex seckeys (parse via c-libnostr's NIP-19, hex fallback — no new dep). Signed-in state shows the npub in the header and gates node-mutating actions (lifecycle keys, future pin/rm/config edits); read-only dashboards work signed-out. v1 = presence + gating + npub display; signing admin actions as nostr events (local audit trail) is v2. The existing persistent node key (`<repo>/nostr.key`) is the default identity when no flag is given and the repo has one.
  7. **Repo viewers** — two offline browse modes: `c-ipfs tui --repo <ipfs-repo-path>` (any c-ipfs repo, read-only: blockstore stats, recent CIDs, master/detail DAG browser — CID list → node links/data, reusing the #40 path-resolution work) and `c-ipfs tui --gitrepo <path>` (git repo browser). Both work with NO daemon (pure offline modes; the TUI's independence principle).
  8. **Git view implementation** — the "C-based git repo utility" the user recalled is **tig** (ncurses C git browser): its log-list/diff-detail split is the layout reference. Implementation decision: **v1 shells out to `git`** (`log --graph --oneline`, `show`, `ls-tree` — the project already shells to git in selfhost/nat-test; zero new deps, works everywhere git exists), **v2 may vendor libgit2 as a submodule** (the user's earlier libgit2 question) only if shelling proves limiting (latency on huge repos, missing blame). No link-time dependency now.
  9. **Continuous layout transitions (ratatui-relu, reviewed 2026-12-03 at the user's pointer)** — `../ratatui-relu` replaces hard if/else layout branches with **ReLU-gated continuous multiplexing**: `gate = relu(t-0.5) - relu(t-1.5)` gives a soft 0→1 indicator, panel size = `gate*A + (1-gate)*B`, rounded to cells; a `Transition` type linearly interpolates gate values per tick for animation. C translation for phase 5: `static double relu01(double x){return x<0?0:x>1?1:x;}` + `mix(a,b,g)`; drive `t` from terminal cols so the dashboard's third column SLIDES in/out across a resize instead of popping at the 140/100 breakpoints, and per-tick `v += clamp(target-v, ±step)` eases panel geometry. Depends on phase 3's faster tick (2s is too coarse for animation; the async refresh brings a ~100ms loop). Status: phases 1 (responsive), 2 (tabs + master/detail), 4 (lifecycle keys + the tuibox heap-overflow fix, fork commit a52d560) are DONE; 3 (async.h + curl_multi refresh) and 5 (continuous layout) remain.
  10. **Phase 3 design decision (2026-12-03):** the refresh is a FAN-OUT/FAN-IN (six endpoints fetched in parallel), which `curl_multi`'s socket API expresses natively — one `CURLM*` in the existing poll loop (fd set = stdin ∪ curl fds, timeout = min(100ms tick, `curl_multi_timeout`)), a pending-mask for fan-in, parse+redraw when it clears. `async/async.h` fits the SEQUENTIAL await-chains instead: the offline probe ladder (config port → 5011 → 5001) and the lifecycle await-daemon-up become small coroutines pumped by the same loop. Hybrid: curl_multi for parallelism, async.h where control flow is genuinely sequential — no threads, no locks, ~100ms tick for keys/resize/animations.
  11. **Inspiration list (user, 2026-12-03):** [rothgar/awesome-tuis](https://github.com/rothgar/awesome-tuis) — entries mapped to our backlog: **bandwhich** (per-connection bw → the Peers-tab detail pane's per-peer rates once metered), **k9s/lazydocker** (drill-down + hotkey-action idiom → Peers detail actions like `d` dial / `D` disconnect), **lazygit/gitui** (more `--gitrepo` viewer references alongside tig), **Slumber/posting** (REST-client TUI → a possible Api tab that runs `/api/v0` queries interactively), **btop/bashtop** (braille graph polish for the bw sparklines), **rttt/newsboat** (list+detail reading → Nostr tab event browsing).
  12. **TUI config + persistent state (user, 2026-12-03):** two small JSON files (jsmn-parsed, no new deps): `~/.config/c-ipfs/tui.conf` (user-level, like the ignore-rules precedent) for **keymap** (`{"keymap":{"q":"quit","l":"tab-next",...}}` — action names mapped to keys, defaults = today's bindings), **layout defaults** (starting tab, ReLU gate threshold/width, refresh interval, bw history length), and `<repo>/tui.state` for **resume-on-start**: last active tab, peer selection, eased column width — saved on quit, loaded at startup so the dashboard reopens where you left it. Precedence: flag > tui.conf > built-in default. `--nsec` (item 6) also gets a tui.conf home (`admin.nsec_file` — never the key itself in the file).

### 42. TUI/API live-data plumbing (repo/stat, swarm/peers, stats/bw return zeros)
- **Status: DONE 2026-12-03.** (a) `stats/repo` walks `<repo>/blockstore` via the new shared `ipfs_repo_fsrepo_stat_path()` (also used by the TUI offline fallback) — real RepoSize/NumObjects/RepoPath. (b) `swarm/peers` merges the peerstore-CONNECTED list with BOTH v2 session registries (`ipfs_v2_listen_sessions_snapshot` inbound + `ipfs_v2_dial_sessions_snapshot` dialed cache) — v2-only peers (e.g. node.gnostr.org) now appear; also fixed the null-loop liveness check that instantly unmarked v2 peers (`last_comm==0` = no legacy session → skip legacy ping). (c) `stats/bw` reads new process-wide yamux payload counters (`libp2p_yamux_bw_totals`, c-libp2p) with delta rates. (d) TUI pubsub panel parses the Topics array ("(no topics)" when empty). Verified live: repo 703MB/2690, 6 peers incl. the public node, real bw totals.
- **Priority: P2** (found 2026-12-03 demoing `c-ipfs tui` live against a daemon). The TUI renders and connects correctly (probe chain finds the daemon, identity/version populate), but several panels stay zero because the LEGACY API endpoints behind them are stubs or read pre-v2 state: (a) `repo/stat` reports 0 B / 0 objects while the blockstore holds 681MB/2690 blocks — it never walks `<repo>/blockstore` (the TUI's own offline fallback does; share that walk or fix the endpoint); (b) `swarm/peers` returns empty even immediately after a successful `swarm connect` to node.gnostr.org — the v2 dialer/session table isn't reflected in whatever the endpoint reads; (c) `stats/bw` counters stay 0 — v2 transport traffic isn't metered; (d) cosmetic: the pubsub panel shows raw `{"Topics":[]}` JSON when empty. Work: wire each endpoint to the live v2 daemon state (peerstore/session registry, blockstore walk, a bw counter in the v2 stream read/write paths), then the TUI panels light up with no TUI changes. Repro: `c-ipfs daemon` + `c-ipfs tui` + `c-ipfs swarm connect <node>` — connect succeeds, panels don't move.

### 41. AS-aware DHT diversity (ASMap consume-side)
- **Priority: P2 hardening** (recorded 2026-12-03, user question re: ../bitcoin-asmap-quorum). Kademlia buckets by XOR distance, so a single ASN (datacenter, botnet) can dominate a node's routing table — the classic eclipse attack, now relevant: the public node (node.gnostr.org) faces real DHT traffic daily. Bitcoin Core solved the analogous problem with ASMap (`-asmap`: bucket peers by mapped ASN, cap per-ASN occupancy). **Implementation decision (2026-12-03, user-confirmed): first-party C, no external dependency** — we implement the Bitcoin Core binary ASMap trie format (bitstream trie + return-code decode, stable and documented in Core's `doc/asmap.md`) ourselves in c-libp2p, consistent with the project's in-tree-C pattern for protocol logic; correctness is pinned by differential tests against Core's checked-in `asmap.raw` fixture (test DATA, vendored like other fixtures — not linked code). The PRODUCER stays external by design: the user's bitcoin-asmap-quorum Rust tool makes the consensus artifact; c-ipfs only reads the `.raw` file (a data interface, like CAR — not a dependency). Plan: (a) C trie reader in c-libp2p + `Swarm.AsMapFile` config; (b) diversity hooks in routing/k_routing.c (per-ASN caps per bucket, diverse-ASN preference on replacement); (c) consensus-artifact distribution over the existing rails — map published as a CID on the public node, announced via kind-1064 nostr events, fetchable by epoch. Queues behind the current chain (DHT compliance #8 first); becomes load-bearing as the public node's routing table grows.

### 40. CLI `cat`/`ls` with `CID/path` arguments — DONE (2026-12-03)
- **Status: done.** Shared walker `exporter_walk_path()` (importer/exporter.c): decodes the head CID (multibase-aware), matches segments against dag-pb link names, and serves a final raw-leaf segment straight from the blockstore (CIDv1-raw by digest — the gateway's fast-path pattern). Wired into: API `cat` (was: whole arg decoded as a CID → 404), API `ls` (same), CLI `cat` offline branch, and a NEW `ls` CLI verb (API-backed when a daemon is up, local otherwise). Also fixed en route: CLI `cat` in API mode posted to `object/get` (root block only — wrong bytes for multi-chunk files); it now uses the `cat` endpoint. Verified offline + API: `ls <dir>` (names + cumulative sizes), `cat <dir>/sub/file` (two-level), 700KB multi-chunk roundtrip. `ipfs get` (#26) already had its own resolution.

### 39. Blossom server (BUD-01/02/04/05) over the IPFS blockstore
- **Status: DONE 2026-12-02.** core/blossom.c on the gateway port: `PUT /upload` (BUD-01 auth: `Authorization: Nostr <base64 kind-24242 event>` fully validated — id+schnorr via the store's new `ipfs_nostr_event_verify_only` — with t/x/expiration tag checks), `GET|HEAD /<sha256>`, `GET /list/<pubkey>` (BUD-05), `DELETE /<sha256>` (BUD-06, uploader-only via tombstoned map). Storage: blobs ≤256KB become raw blocks — their CIDv1 IS the digest, so GET also serves raw blocks added outside Blossom; larger blobs go through the unixfs importer with a digest→CID row in `<repo>/nostr/blossom-map.jsonl`. Gate: `test/scripts/test_blossom.sh` — 9 checks: small (raw) + large (unixfs) round-trips, `/ipfs/<cidv1-raw>` serving the same blob (ordinary-IPFS proof), list, delete by non-uploader 404 / by uploader 200→GET 404, bogus-auth 401. Two real bugs found+fixed en route: the gateway crashed on raw-leaf CIDs (dag-pb traversal read raw bytes as protobuf links — new raw fast path in api_serve_gateway_internal) and gateway connection threads needed 8MB stacks (importer chunk frames overflow macOS's 512KB secondary-thread default). BUD-04 (ranges) rides the existing Range support on /ipfs/ paths.

### 37. ipfs+libp2p+nostr hybrid: nostr events as a libp2p citizen
- **Status: phases (a)+(b) DONE 2026-12-02.** `/nostr/1.0.0` stream protocol (core/nostr_stream.c) registered in the daemon's v2 dispatch + identify served list: NIP-01 JSON arrays as msgio varint-framed messages, handled by the shared engine `nostr/nip01.c` (same code as the #38 ws relay — one protocol implementation, two transports). Local event store landed with #38 (phase b). Gossipsub bridge, inbound half: verified publishes on topic `nostr` feed the node's store (`ipfs_pubsub_handle_message`; inbound-only so no loops — hub forwarding already relays to subscribers). Gate: `test/scripts/test_nostr_stream.sh` — part 1 dials a live daemon over the v2 stack (EVENT→OK / duplicate / REQ→EVENT+EOSE via `test/test_nostr_stream_client.c` + the new `ipfs_v2_stream_drain_identify()` bridge helper), part 2 publishes an event from a second node on topic `nostr` and reads it back from the first node's store through the ws relay. Remaining: (c) OUTBOUND bridging to configured wss relays + rbsr sync (needs #25's query_single wiring), (d) NIP-94/40 tags on publish.
- **Design (recorded 2026-12-02, user question).** The pieces already in-tree: NIP-01 relay comms over wss (#25), NIP-34 git events (nostril + nostr/git.c), PIP manifests (kind 39078), the kind registry, rbsr for sync, nostr_hybrid_routing, and the gossipsub mini-hub. Decisions:
  1. **c-libp2p message types for nostr?** NO protobuf re-encode — the signed JSON event IS canonical; `/nostr/1.0.0` carries NIP-01 JSON arrays as length-prefixed messages. Value = transport diversity, not new types. (Implemented exactly so.)
  2. **Kinds/NIPs to augment:** NIP-94 (file metadata tags on kind-1064), NIP-40 (expiration) for pin announcements, kind-39078/1064 wired into DHT provider records.
  3. **Hybrid shape:** gossipsub topic `nostr` ↔ local store ↔ wss relays (#25 client) — a bidirectional relay between the libp2p mesh and classic nostr relays; rbsr reconciles missed events.

### 36. Terminal UI (`c-ipfs tui` — the c-ipfs "ipfswatch")
- **Priority: P3** (recorded 2026-12-02, user request; c-ipfs extension — reference design: whyrusleeping/ipfs-watch). Vendored as a submodule: [RandyMcMillan/tuibox](https://github.com/RandyMcMillan/tuibox) (fork of Cubified/tuibox; single-header C, no dependencies, Linux/macOS/Windows) at thirdparty/tuibox/ — consistent with the project's vendoring style. New CLI verb `c-ipfs tui`: connects to the local daemon's HTTP API and renders the ipfs-watch panel set — identity/version, **bandwidth in/out with rate history as braille/ASCII sparklines** (repeated stats-bw polls, delta-computed — the signature ipfs-watch view), peer count + per-peer addrs over time, DHT routing-table size, repo stats, pubsub topics/peers (the #17 hub snapshots), gateway/API endpoints — refreshing on a 1-2s tick, `q` to quit; falls back to on-disk repo stats when no daemon answers. Everything displayed already has an API route, so the TUI is a pure consumer (no new daemon surface). Shipped 2026-12-02: `c-ipfs tui` (alias `watch`) — header (peer id + version), bandwidth totals/rates with sparkline history, peers, repo/DHT stats, pubsub hub state; 2s refresh, q to quit; 0x0-winsize ptys handled. Found and fixed en route: the legacy HTTP API stalled EVERY bodyless request a flat 5s in read_all (no Content-Length => read-until-timeout) — the API now skips the body read when none is declared (5.01s -> 0.008s per request; every gate got faster). Gate: test_tui.sh (headless pty render + live-data assertions), in CI.

### 35. Ignore rules for `ipfs add` (.ipfsignore / --ignore-rules-path) — DONE (2026-12-02)
- **Status: done.** New importer/ignore.c: gitignore-subset matcher (`*` within segments, `**` across segments incl. the zero-segment case where `dir/**` matches `dir` itself, `?`, leading-`/` anchored, slash-less patterns match basenames at any depth, `!` negation, last-match-wins). Sources, lowest to highest precedence: global `~/.config/c-ipfs/ignore` ($HOME respected), `--ignore-rules-path <file>` (both space and = forms), and the walk root's `.ipfsignore`. Kubo behavior mirrored exactly where discovered: `.ipfsignore` is NEVER added (kubo treats it like git treats .git), and trailing-`/` rules match nothing (kubo has no gitignore dir-only semantics). Per-SUBdirectory .ipfsignore files are v2 (root-scoped only, matching kubo's flag semantics). Gate: test_ipfsignore.sh — CID-identical to kubo for the .ipfsignore convention, the flag with mixed patterns, and plain adds of dotfile trees; plus the global-rules extension. Wired into helia-interop.yml. Also fixed en route: add's arg parser treated flags like -r as file paths.

### 34. WebAssembly (c-ipfs/c-libp2p wasm)
- **Plan:** docs/PLAN_LONGTAIL.md #7; intent stub in `wasm/README.md`. Phases: (A) codec kit to wasm32/emscripten (cid/multihash/dag-pb/dag-cbor/unixfs/CAR) with a helia interop gate (JS cross-check vs @multiformats/@ipld/@helia); (B) full v2 stack under WASI/wasmtime with wasi:sockets — kubo interop gate (`swarm connect` + `cat` from wasmtime); (C) browser full node (wss-only, single-threaded transport rework) — decision point after #29. Phase A slots after the CAR module (#28).
- **Priority: P3**
- **Complexity:** A: Medium; B: High; C: High

## c-libp2p Workstream Detail

Everything below lives in the **c-libp2p submodule** (separate repo; changes
need a submodule commit + pointer bump in c-ipfs). Done-this-session items
are marked with their submodule SHA for archaeology.

### Landed this session (verified against Kubo v0.43.1)

| SHA | Change | Verified by |
|---|---|---|
| `b36df98` | Spec-framed `/ipfs/kad/1.0.0`: `kad_stream` on SessionContext, `upgrade_stream_with_dialer`, msgio varint send/receive | publish no longer crashes; kad dispatch reaches handlers |
| `7cb6866` | v2 yamux session refcount (owner + per-stream) | SIGSEGV in `yamux_stream_close` gone |
| `7f78e24` | `send_message_nearest_x` reuses live sessions; `dht_serve` DBG_SCOPE | crash report 13:06:15 fixed |
| `30f967b` | Identify protocols field (3) sent | Kubo adds c-ipfs as DHT-queryable |
| `36f752d` | Advertise only served protocols | — |
| `4aea54a` | v2 yamux routes frames for accepted streams to stream buffers | bitswap regression green |
| `9b2e209` | **v2 yamux single-reader session** (reader thread, per-stream cond vars, register-before-pop, write_mutex) + **noise read unlock** (blocking raw read no longer holds rw_mutex) | **kubo ping c-ipfs 3/3 pongs**; bitswap green |
| `6adb29b` | `libp2p_conn_dialer_get_raw_stream` (unframed protocols) | ping raw payload exchange |
| `9c1993f` | v2 client unified under the single-reader yamux (dialer side) | v0.1.21: kubo reuse 3/3 pongs |
| `2a819e0` | **QUIC interop**: listener handshake inference, pending re-link, `engine_lock`+`sched_yield`, TLS-cert peer attribution (Ed25519 identity-multihash IDs), dial-side `quic_dial_open_stream`, peerstore borrowed-id fix, base58 leading-zero fix | **v0.1.25: all 3 QUIC interop tests vs kubo green** |

### Still needed in c-libp2p, in c-ipfs-blocking order

0. ~~**v2 yamux server-side `stream_open` blocks forever**~~ — RESOLVED
   2026-11-28 (c-libp2p `63d4dfb`). Our reader never ACKed inbound SYNs;
   go-yamux does. Listener-initiated streams (identify push, relay stop)
   deadlocked against any non-go peer. Listed for archaeology.
1. **v1 yamux FIN semantics — P0 for connection longevity.** A FIN on any
   stream makes the v1 connection read pump exit ("Unable to do network
   read … Exiting the read"), killing the whole connection. Kubo opens and
   closes streams constantly (identify, per-request bitswap); every graceful
   stream close currently destroys the connection. Files:
   `c-libp2p/yamux/{session.c,stream.c,yamux.c}`. Fix: FIN marks the stream
   EOF (drain then 0-reads), pump continues. Effort: medium. Unblocks:
   long-lived connections to Kubo, relay, everything session-oriented.
1a. ~~**v2 session-initialization defect on Nth connection**~~ — RESOLVED
   2026-11-29 (c-libp2p `stream_accept` targeted pop). The accept loop
   peeked the pending-list head, unlocked to allocate/register the stream
   ctx, and then popped the head — but the reader PREPENDS new SYNs, so on
   busy sessions the head changed in between: the wrong entry was popped,
   the real stream's buffered data was orphaned, ghost stream ctxs
   appeared (traces showed streams 3/4 on a connection that only had 1/2),
   and the peer's protocol read hung (the "4th-connection stall" that
   blocked kubo relay E2E).  Accept now pops the entry BY STREAM ID under
   the mutex.  Repro that failed before (reserve, serve+connect, autonat
   as the 4th connection) now passes with the autonat probe returning
   status=0.  Known remaining: the serve/connect relay path is timing-
   flaky under rapid sequential connections (hop negotiate occasionally
   fails on the 2nd connection) — under investigation.
2. ~~**v2 noise buffered-plaintext desync**~~ — RESOLVED 2026-11-28. The suspected
   noise-layer desync (garbage 19-byte protocol read; later type=0 stream=446
   len=65536 frames) was actually a double-reader race in
   `yamux_ensure_reader`: `reader_started` was set after `pthread_create`, so
   a session thread doing stream_open (push) followed by stream_accept spawned
   TWO reader threads that interleaved wire reads. Fixed in c-libp2p `03d0c00`;
   the noise serve path was verified sequential and correct via interleaved
   tracing (avail_before/count/frame_len logging, cf4be25).
3. **v1/v2 header symbol collision — latent ABI hazard.** `core/v2_listen.c`
   includes `libp2p/conn/yamux.h` which resolves to the **v1** header
   (include-path order) while linking the **v2** implementation — it works
   only because both are pointer-compatible today. NOTE: do NOT fix via
   include-order shuffling (v0.1.15 broke Ubuntu/GCC, reverted v0.1.20);
   fix by disambiguated header paths. Effort: low-medium. Unblocks:
   confidence in every future v2 change.
4. **Legacy dialer reentrancy (v1 `join_swarm`) — P1.** Re-running the dial
   on a live connection crashes (`libp2p_net_multistream_ready`, NULL+0x1c).
   Worked around in `send_message_nearest_x`; the general fix is the v2
   stack owning dials. Files: `c-libp2p/conn/dialer.c`. Effort: high.
   Unblocks: any concurrent-dial workload (DHT walks under load).
5. **Relay v2 CONNECT/stop bridging — P1.** Hop RESERVE landed (v0.1.32)
   and CONNECT/stop bridging is green (v0.1.34, echo verified through the
   relay). Remaining: the `/p2p-circuit` dialer/listener so c-ipfs is also
   a relay CLIENT (reserver side currently echoes as a documented
   loopback), and kubo E2E (kubo's relay client waits for an AutoNAT
   verdict — item 7). Files: `c-libp2p/relay/` (done), `core/relay.c`,
   `transport/swarm_dialer_v2_bridge.c`, new circuit-dial plumbing.
6. **AutoNAT — P1.** Encoder length bug (1-byte, >127 overflow,
   `c-libp2p/autonat/autonat.c:51-62` — same defect class as relay item 2
   above, fix with varint lengths), then the `/libp2p/autonat/1.0.0`
   protocol handler (DialRequest → dial-back verdict → DialResponse),
   reachability probing, and client integration. Effort: medium. Unblocks:
   relay decisions, address confidence, kubo relay-client E2E (kubo only
   reserves on static relays after an AutoNAT private verdict).
7. **DCUtR hole punching — P1.** After relay + AutoNAT. `/libp2p/dcutr`
   connect + sync protobufs, simultaneous dial coordination via relayed
   connections. Effort: medium.
8. **Identify completion — P2.** observedAddr (field 4) needs the listener's
   view of the peer address plumbed into `identify_v2_ipfs.c`;
   `/ipfs/id/push/1.0.0` handler + trigger on address change. Files:
   `c-libp2p/v2/src/identify/`, `core/v2_listen.c`. Effort: low-medium.
   Unblocks: observed-address NAT feedback, correct provider addresses.
   NOTE: pushing identify from the listener needs item 0 (server stream_open).
9. **Dead code removal — P3.** SECIO (`c-libp2p/secio/`, registration in
    c-ipfs), mplex scaffold, old mainline-style UDP DHT
    (`c-libp2p/routing/{dht.c,kademlia.c}` — verify nothing references them,
    then delete). Effort: low. Unblocks: smaller review surface.
10. **yamux PING/GO_AWAY (v1) — P3.** v2 handles control frames; v1 ignores
    them. Effort: low. Unblocks: keepalive correctness under NAT timeouts.

---

## Quick Reference: What Works Right Now

| Feature | Status | Evidence |
|---------|--------|----------|
| C FFI library interface | Done | 6 FFI tests pass; API mirrors Kubo FFI |
| CIDv0/v1, multihash, multibase | Verified | CIDv0 + CIDv1/base32 exercised against kubo in `test_kubo_dag.sh` (dag-cbor CIDv1 fetch+parse) |
| DAG-PB blocks | Verified (consume) | Fetches kubo DAGs byte-exact: file, dir children, 1MiB chunked, dag-cbor leaf (`test_kubo_dag.sh`) |
| UnixFS import/export | Produce: single-block exact | `add` CID parity vs kubo exact for single-block; multi-chunk/dir DAG shape diverges (layout; `test_cid_parity.sh`, STRICT_PARITY=1 to gate) |
| FlatFS / LMDB repo | Partial | Unit tests pass |
| TCP transport + multistream | Partial | v2 stack live in daemon (IPv4 listen, v4/v6 dial) |
| SECIO | Dead weight | Still registered (`core/ipfs_node.c:46`) but never negotiated; delete |
| Yamux | Partial — good | v2 single-reader session (Kubo-verified, v0.1.12); v1 FIN kills connections (c-libp2p workstream #1) |
| `ipfs init` | Fixed | Empty-dir bug resolved |
| `ipfs swarm peers` | Done | Returns JSON peer list |
| `ipfs add/cat/get/id` | Partial | Basic smoke tests pass |
| `ipfs ping` | Done | Both directions vs Kubo, TCP and QUIC (v0.1.12, v0.1.25) |
| QUIC (quic-v1) | Done (HAS_LSQUIC) | Kubo interop ×3 tests green ×2 runs (v0.1.25, c-libp2p `2a819e0`) |
| WebSocket | Partial | Dial fallback only; no listener (P2 #16) |
| Identify | Done (caveats) | Live in daemon; protocols field + id/push done (v0.1.19); observedAddr open (P1 #14) |
| Bitswap | Partial→Done (inbound) | Kubo fetches from c-ipfs over TCP (v0.1.22) and QUIC (v0.1.25); DHT provider behavior still P1 #8/#9 |
| DHT (kad/1.0.0) | Partial | All 6 message types; 2-round lookup cap, provide-to-all, 127.0.0.1 provider addr (P1 #8) |
| Noise XX | Done | Inbound + outbound handshake completes against Kubo; `swarm connect` exits 0 |
| Inbound kad/bitswap dispatch | Done | v2 dispatch adapter serves kad/bitswap/ping on TCP and QUIC (v0.1.22/v0.1.25) |
| Gossipsub | Scaffold — wire-broken | GRAFT/PRUNE field numbers off, wrong version string, no handler (P2 #17) |
| NAT traversal (relay/AutoNAT/DCUtR) | Mostly done | Relay v2 server+client verified vs kubo and Helia; AutoNAT dial-back done; DCUtR handshake+auto-trigger done — connection upgrade, reservation refresh, real-NAT verification remain (P1 #13/#24, `docs/INTEROP.md`) |

---

## Recommended Next Session Order

Completed since this list was written: #1 (dispatch, v0.1.1–v0.1.3), #2
(ping inbound, v0.1.11–v0.1.12), #6 (provide/lookup behavior, v0.1.5),
#7 (IPNS sequence, v0.1.7), #5 (identify protocols field, v0.1.6; observedAddr
still open), #4 (v2 client single-reader, v0.1.21), #5 QUIC interop
(v0.1.24 build hygiene + v0.1.25 interop, c-libp2p `2a819e0`), and **the
circuit relay v2 protocol + AutoNAT server (2026-11-30, both roles verified —
see #13)**. Remaining order:

1. **Crypto key-type coverage (P1 #22)** — TOP REMAINING (recorded 2026-11-30,
   do not forget): add secp256k1 + ECDSA peer-key verify, give the v1 path
   Ed25519, and resolve the OpenSSL/BoringSSL Ed25519 asymmetry. Real
   implementation work, not a quick fix.
2. **DHT iterative-lookup client (P1 #8)** — TOP REMAINING (recorded
   2026-11-30, do not forget): `routing/online.c` terminates lookup after 2
   rounds and provide-to-all / hardcoded-127.0.0.1 provider addrs. Make it a
   standards-compatible iterative Kademlia client (alpha=3, K=20, iterate until
   no closer peers; provide to the K closest with observed addrs). Real
   implementation work.
3. **Multiaddr binary spec-compliance (P1 #23)** — varint the code field
   (encode+decode) + fix length prefixes, then correct codes (udp→273,
   p2p→421) and add webtransport. Foundational for modern-addr binary interop.
4. **Relay daemon integration (P1 #13) + DCUtR (P1 #24)** — relay *protocol* is
   done; remaining is daemon autorelay (auto-reserve on private verdict, maintain
   reservations, advertise circuit addrs), the `/p2p-circuit` listener (hand
   relayed inbound to the swarm instead of the echo loopback), and then
   `/libp2p/dcutr` hole punching (see #24 — depends on the listener + observedAddr #14).
5. **c-libp2p workstream #1 — v1 yamux FIN semantics** (P0): FIN must half-close
   the stream, not kill the connection read pump. Highest-leverage remaining
   c-libp2p item for Kubo session longevity.
6. **Kubo `name resolve` investigation** (P1 #11 follow-up): c-ipfs
   publish/self-resolve verified; Kubo emits no DHT queries in the hermetic
   single-peer setup — determine the gating (RT readiness vs record
   validation) with `GOLOG_LOG_LEVEL="dht=debug,ipns=debug"`.
7. **Identify observedAddr (P1 #14)**: plumb the listener's view of the peer
   address into `identify_v2_ipfs.c`.
8. **Cached QUIC sessions + HAS_LSQUIC CI wiring (P2 #15 caveats)**: reuse
   connections for the bitswap send-back; add a QUIC CI job.
9. **Fix gossipsub wire defects (P2 #17)** before any pubsub wiring: field
   numbers, `/meshsub/1.1.0`, then register the handler.
