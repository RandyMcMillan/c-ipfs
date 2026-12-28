# Interop Shims & Cross-Implementation Gaps

This file is the register of every deliberate **interop shim** c-ipfs carries
for other libp2p implementations, plus the **known cross-implementation gaps**
we are still tracking. A shim is any place where c-ipfs deviates from its own
defaults to accommodate another implementation's behavior. Each entry says
where it lives, why it exists, and when it can be removed.

If you add a shim, add an entry here in the same commit. If you remove one,
delete the entry.

## Implementations we track

| Implementation | Version tracked | Role | Harness |
|---|---|---|---|
| kubo (Go) | v0.43.0 | reference implementation | `.github/workflows/kubo-interop.yml`, `test/scripts/test_kubo_*.sh` |
| JS libp2p / Helia | see `helia/package.json` pins (table in `helia/README.md`) | third implementation | `.github/workflows/helia-interop.yml`, `test/scripts/test_helia_interop.sh` |

## Active shims

### 0. gossipsub strict signatures vs pre-0.4.5 c-ipfs senders

- **Where:** `core/pubsub.c` `ipfs_pubsub_handle_message` (the #17
  strict-signature drop), interacting with the 0.4.5 identity-key fix
  (`core/ipfs_node.c`, the dialer/box correction).
- **What:** a c-ipfs daemon older than 0.4.5 publishing to a ≥0.4.5 peer
  has its messages **dropped: "signature invalid"**. New→old and
  new→new verify cleanly (MM-verified both directions, ~2 s delivery).
- **Why:** pre-0.4.5 builds signed gossipsub envelopes through the broken
  `&box.rsa` key path (empty on ed25519 nodes); old verifiers accepted
  the same wrong bytes symmetrically, the corrected verifier rejects
  them. The rejection is correct behavior — the fix is on the sender.
- **Status:** intentional boundary, not a code shim: upgrade senders to
  ≥0.4.5. Registered here so the dropped-message log line is not
  mistaken for a live bug in current code.

### 1. yamux `stream_open` SYN-ACK deadline (JS-yamux)

- **Where:** `c-libp2p/v2/src/conn/yamux.c`, `libp2p_yamux_stream_open` (c-libp2p `9291c19`).
- **What:** opening an outbound yamux stream waits at most **1 s** for the
  peer's SYN-ACK (a WINDOW_UPDATE+ACK frame); on timeout it logs under
  `DEBUG_yamux` and proceeds anyway.
- **Why:** go-yamux (kubo) sends an explicit SYN-ACK for every new stream;
  **JS-yamux (`@libp2p/yamux`, used by Helia) never does**. Before this shim,
  every c-ipfs-initiated stream to a JS peer blocked forever in
  `pthread_cond_wait` — this was the exact blocker for the relay RESERVE
  against Helia.
- **Cost:** up to 1 s added latency per outbound stream toward peers that
  never ACK. Peers that do ACK (go) are unaffected — the wait ends on the ACK
  in milliseconds.
- **Removal criteria:** the stream is protocol-legal without the ACK (the
  initial window is implicit), so this can stay; revisit if `@libp2p/yamux`
  starts sending SYN-ACKs, or if we implement the full yamux ACK model (send
  our own ACKs and treat any inbound frame on a stream as an implicit ACK),
  at which point the wait can become event-driven again.

### 2. `NO_BOOTSTRAP=1` in the Helia harness

- **Where:** `helia/server.js` (`peerDiscovery: process.env.NO_BOOTSTRAP ? [] : [bootstrap(...)]`).
- **What:** disables the public bootstrap list on the headless Helia node.
- **Why:** deterministic local/CI testing without public-network churn
  (random peers dialing the harness mid-test). Not a protocol shim — a test
  harness control. Used by `test/scripts/test_helia_interop.sh` and
  `make helia-serve`.

### 3. Relaxed TLS certificate checks on the wss dial

- **Where:** `c-libp2p/v2/src/net/ws_dial.c`, `libp2p_net_ws_dial_ex` with
  `use_tls=1` (`LCCSCF_USE_SSL | LCCSCF_ALLOW_SELFSIGNED |
  LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK`).
- **What:** the wss transport does not verify the server certificate chain
  or hostname.
- **Why:** libp2p's WebSocket transport does not derive peer authentication
  from the carrier TLS — the libp2p security handshake (`/tls/1.0.0` or
  `/noise`) that runs over the stream authenticates the peer's libp2p
  identity key, so a wrong carrier TLS cert cannot impersonate a peer.
  Carrier TLS here is only the CDN-friendly transport. go-libp2p verifies
  by default (with system roots); we carry no CA bundle in the lws client
  context, and public pinning providers rotate through CDNs with varying chains.
- **Cost:** a network attacker can terminate the carrier TLS layer and
  observe metadata or drop (but not read or forge) traffic — equivalent to
  the threat model of plain `/ws`, which is also legal libp2p. Traffic
  content stays end-to-end encrypted by `/tls/1.0.0` or `/noise`.
- **Removal criteria:** plumb a system CA bundle into the lws client context
  (`client_ssl_ca_filepath`) and verify by default, keeping the relaxed
  flags behind an env/config opt-out for exotic provider setups.

### 4. Loopback-only `start_api` on FFI node handles (gnostr-pool hard rule)

- **Where:** `ffi/ffi.c` `ipfs_ffi_node_start_api` → `core/api_kubo_rpc.c`
  `ipfs_http_rpc_start(loopback_only)` (#49 phase 5).
- **What:** the FFI API listener refuses non-127.x binds unless
  `IPFS_FFI_ALLOW_NON_LOOPBACK_API=1` is set.
- **Why:** the CoreAPI is WRITABLE; the pool's AGENTS.md hard-rules
  loopback-only for embedded nodes (N in-process nodes, each with a
  loopback CoreAPI). The kubo FFI binds whatever it is given.
- **Cost:** a call that succeeds on the kubo FFI (bind 0.0.0.0) fails on
  ours without the env opt-in. Fail-closed by design.
- **Removal criteria:** none — consumer-required security posture.

### 5. Invalid-signature strike/ban instead of gossipsub scoring

- **Where:** `core/pubsub.c` (`ipfs_pubsub_sig_banned/strike/reset`, the
  inbound publish path; #49 phase 3 slice 2d).
- **What:** 10 invalid-signature publishes inside 60s from one peer → 600s
  ban; banned peers' publishes drop BEFORE the RSA verify (the verify is
  the CPU cost the ban exists to avoid).
- **Why:** kubo answers invalid-sig floods with gossipsub scoring; our
  mini-hub has no scoring engine (#17b). The hard bound defuses the
  verifier CPU-DoS at ~zero cost.
- **Cost:** stricter than kubo — a buggy-but-honest peer sending 10 bad
  signatures in a minute is banned for 10 minutes rather than
  score-penalized gradually. Wire behavior (drop invalid) is identical.
- **Removal criteria:** when #17b lands real per-topic scoring, the
  strike/ban can fold into it.

### 6. 30s keepalive on /api/v0/pubsub/sub streams

- **Where:** `core/http_request.c` `ipfs_core_http_pubsub_sub_stream`
  (PUBSUB_SUB_KEEPALIVE_TICKS).
- **What:** a `\n` chunk every 30s on idle subscription streams.
- **Why:** dead-client detection on long-lived NDJSON streams; kubo sends
  nothing (its streams rely on TCP). Deviation since #49 phase 2.
- **Cost:** 1 byte per 30s per idle stream; kubo-shaped consumers parse
  NDJSON line-wise and skip blank lines (verified against kubo 0.43.1 in
  the phase-2 differential gate).
- **Removal criteria:** keep; harmless to kubo-shaped consumers.

### 7. Strict BUD auth binding (blossom-rs `verify_blossom_auth_bound` parity)

- **Where:** `core/blossom.c` `auth_verify`/`auth_parse_tags`; base64url
  normalization lives in `auth_verify` (`-`/`_` → `+/`, padding restored).
- **What:** kind-24242 auth events must carry each of `t`, `x` (upload/
  delete), `expiration`, `server`, `u`, `method` EXACTLY ONCE as 2-element
  tags with values bound to this request: `server` = `scheme://Host`,
  `u` = `scheme://Host` + full request target (query included), `method` =
  uppercase HTTP method; scheme comes from `X-Forwarded-Proto` when
  present. Tight validity window: `created_at` in [now−60s, now+30s],
  `expiration` in [now, created_at+120s].
- **Why:** blossom-rs rejects anything looser (missing/duplicate/malformed
  tags per `verify_unique_tag`); loose binding made auth events replayable
  across methods/URLs. The base64url normalization predates this entry:
  BUD-01 events ride base64url-unpadded and our decoder wants padded
  standard alphabet (found when the rust BUD oracle's uploads 401'd).
- **Cost:** spec clients (blossom-rs client among them, verified in
  `rust/cipfs/tests/bud_oracle.rs`) already send the full tag set; legacy
  minimal-tag clients get 401.
- **Removal criteria:** keep; matches the reference implementation.

### 8. Blossom mirror (BUD-04) positive round-trip needs a public origin

- **Where:** `core/blossom.c` `is_blocked_mirror_ip` / `mirror_fetch`.
- **What:** the mirror SSRF blocklist covers loopback, RFC-1918, CGNAT
  (100.64/10), link-local, multicast/reserved, and the documentation
  ranges — 1:1 with blossom-rs `is_blocked_mirror_ip` — so EVERY local
  address is rejected. A positive mirror round-trip can only run against a
  non-blocked (public) http origin: `MIRROR_ORIGIN_URL` in
  `test/scripts/test_blossom.sh`, `CIPFS_MIRROR_ORIGIN_URL` in
  `rust/cipfs/tests/bud_oracle.rs`.
- **Why:** single-machine tests can only exercise the guards (loopback,
  userinfo, scheme, private range — same surface blossom-rs itself
  tests); multi-machine/droplet runs cover the positive path.
- **Removal criteria:** keep; identical constraint in the reference
  implementation.

### 9. Negentropy relay sync (strfry/hoytech framing compatibility)

- **Where:** `nostr/negentropy.c` (protocol v1 engine), `nostr/nip01.c`
  (NEG-OPEN/NEG-MSG/NEG-CLOSE relay side), `nostr/nostr_client.c`
  (`ipfs_nostr_relay_neg_sync`), `cmd/ipfs/nostr.c` (`negsync` verb).
- **What:** c-ipfs relays and clients speak the strfry nostr framing
  (`["NEG-OPEN", sub, filter, hex]`, `NEG-MSG`, `NEG-ERR`, `NEG-CLOSE`)
  over protocol version `0x61` — byte-format per
  hoytech/negentropy `docs/negentropy-protocol-v1.md`: varint bounds with
  delta-encoded timestamps, infinity encoded as timestamp-varint 0
  **followed by the (zero) prefix-length varint** (the Bound grammar has
  no infinity exception — an early "lone zero byte" deviation of ours was
  caught by the strfry wire differential: strfry read the mode byte as the
  length and failed "parse ends prematurely"), mode 0 Skip / 1 Fingerprint
  (SHA-256 of the LE-u256 id sum ‖ varint(count), first 16 bytes) / 2
  IdList, and Skip answers are **materialized** so response ranges cover
  the peer's ranges exactly (an all-skip response is the empty message =
  terminate).
- **Deliberate deviations from the C++ reference (all permitted by the
  spec, which defines splitting as implementation-defined):** mismatch
  split is even-count buckets of ≤512 records (never one fingerprint
  answered by one fingerprint — the spec's non-termination warning),
  always ≥2 buckets; the server echoes its IdList for a client's IdList
  (reference answers with its own ranges; echoing is the base case and
  converges in the same round count for realistic sets); no frame-size
  limit (messages are bounded by the 1 MiB reconciliation cap; overflow
  aborts the sync rather than fragmenting).
- **Why:** relay-to-relay sync must interop with the existing strfry
  fleet, not just c-ipfs-to-c-ipfs — that is the point of the shim.
- **Status:** engine conformance is covered in-process by
  `test/nostr/test_negentropy.h` (1v1, 1200v1200 bucketed with exact
  symmetric difference, same-timestamp prefix-bound sliver, version
  downgrade); c-ipfs↔c-ipfs live two-direction sync verified
  (fetch+push, idempotent re-sync). **Measured against live strfry**
  (ghcr.io/hoytech/strfry, 1.1.2-150-ge96f967, docker): our client
  completed a full NEG-OPEN/MSG exchange against the reference relay —
  converged state, idempotent re-sync, zero parse errors after the
  infinity-bound fix above. Both parsers validated each other's bytes
  (the wire grammar is direction-symmetric). Not yet covered: a
  strfry-initiated relay-to-relay sync against our server (this strfry
  predates the `sync` subcommand) — tracked, low residual risk.
- **Removal criteria:** n/a — this IS the compatibility surface; only the
  strfry-initiated-sync caveat can be removed (needs a strfry with the
  `sync` subcommand pointed at a c-ipfs relay).

### 10. Kubo-style DHT query-param dispatch on bare `/api/v0/dht`

- **Where:** `core/http_request.c` `ipfs_core_http_process_dht`
  (`http_param_value` fallback), from the pr-24 DHT fix (`7f6220d`).
- **What:** kubo exposes DHT actions as path segments
  (`/api/v0/dht/provide`, `/api/v0/dht/findprovs`, `/api/v0/dht/get`),
  but some tooling drives the bare `/api/v0/dht` path with the action in
  query params (`?arg=<cid>&provide=true` / `&findprovs=true`), where the
  router leaves `sub_command` NULL. c-ipfs dispatches the path-segment
  forms first (NULL-safe — the bare path used to segfault the daemon on
  `strcmp(NULL, "provide")`), then falls back to the `provide` /
  `findprovs` query params, treating their absence or literal `false`
  as "no action".
- **Why:** the query-param form is a kubo-side calling convention; the
  accommodation keeps one endpoint serving both shapes.
- **Status:** registered shim. Removal criteria: n/a while kubo clients
  use both forms; the NULL guard stays regardless.

## Known cross-implementation limitations

### Relay behavior matrix (measured 2026-12-09, pool + comms gate)

Fresh-key publishing behavior varies per relay and per kind — plan
fallback relays, never a single one:

| Relay | kind 1 note | kind 4 DM | failure mode |
|---|---|---|---|
| offchain.pub | accepts + serves | **WoT-blocked** | kind 4 from fresh pubkeys never serves |
| nos.lol | — | accepts + serves | (rate-limits chatty repeat publishers) |
| damus | — | silent | answers OK then never serves; also 503s CI publishers via Cloudflare |
| relay.nostr.info | — | rejected | explicit `blocked: not accepted by this relay` |

**Relay silence** (pool finding, distinct from shadow-dropping): a
relay may accept a *valid* event and return **no OK frame at all** —
proven with the same envelope accepted three silences then two accepts.
Our client treats missing-OK as failure (`nostr_publish` errors), so a
silent relay reads as a dial/publish failure, not a soft-drop. The
comms gate's default relay is offchain.pub for kind 1 for exactly these
reasons; kind-4 traffic should prefer nos.lol or our own droplet relay
(`ws://209.38.92.146:7777`).


### kubo registers /libp2p/dcutr only with a public address

go-libp2p's holepunch service installs its `/libp2p/dcutr` handler only after
the host has a globally-routable address (`waitForPublicAddr` →
`HolePunchAddrs()` filters `manet.IsPublicAddr`; go-libp2p v0.49.0). On
localhost/LAN, kubo answers `na` to the dcutr proposal and never initiates —
so kubo<->c-ipfs DCUtR cannot be tested locally **by go-libp2p design**
(verified 2026-11-30 against kubo 0.43.1; no kubo config overrides it —
`Swarm.ForceReachability` does not exist in 0.43, and autorelay engagement
alone is insufficient without a public observed addr). c-ipfs has no such
gate. **Escape hatch found 2026-11-30:** a globally-routable **IPv6** listen
addr passes the same `IsPublicAddr` gate — `PUBLIC=1 ./scripts/nat-test.sh dial`
gives the kubo dialer real v4+v6 listeners and the full DCUtR upgrade
completes on an IPv6 LAN with no VPS (verified against kubo 0.43.0).
Real-NAT procedure: `docs/TESTING_REAL_NAT.md`.

### act (Docker Desktop, linux/arm64): relay closes the noise handshake

Running the `nat-triangle` workflow job under act on Apple Silicon fails at
the client reserve: Helia accepts the TCP connection and EOFs during the
noise handshake (`stream read: short frame header (-1)` right after the
/multistream header). The identical job is green on real CI (x86_64
ubuntu-latest), and on macOS arm64 hosts — so this is specific to the
containerized linux/arm64 build (gcc 13 vs clang; suspect latent UB in the
noise path). Not a gate; investigate if arm64-linux becomes a target.
Also under act: actions/upload-artifact cannot upload (no runtime token) —
the triangle script therefore dumps its logs to stdout with `cat -v` on
failure.

### Mini-hub announce cadence vs kubo's ~1s gossipsub heartbeat

Our mesh re-announces subscriptions every 60s, on local subscribe, and on
v2 session-up (#49 finding g); kubo's gossipsub runs a ~1s heartbeat with
full mesh maintenance (GRAFT/PRUNE, scoring, IHAVE/IWANT gossip). First
propagation to a (re)connected peer is immediate (the session-up kick) and
publisher-restart heal is bounded by the 60s re-dial pass, but mesh-wide
convergence in a large MIXED topology is slower and partial — no scoring,
no gossip-driven fetch beyond the leaf IWANT pull. All-c-ipfs meshes (the
gnostr-pool deployment) and the gated kubo interop paths are unaffected.

## Resolved cross-implementation gaps

### Helia dropped the c-ipfs connection ~10-14 s after RESERVE — FIXED

- **Was:** after a successful autorelay RESERVE, Helia RST every stream and
  sent GO_AWAY ~10-14 s in; the reservation survived but inbound relay
  routing could not work.
- **Root cause (two cooperating bugs, found 2026-11-30):**
  1. **c-ipfs missed FIN on WINDOW_UPDATE frames.** go-yamux closes a stream
     with an empty DATA+FIN; **js-yamux closes with FIN on a WINDOW_UPDATE
     frame**. The v2 reader's WINDOW_UPDATE branch `continue`d before the FIN
     check, so the stream never EOF'd, the ping handler never exited, and our
     FIN was never sent (and `stream_close` would have suppressed it anyway,
     since peer-FIN had not yet been distinguished from local close).
  2. **js-libp2p aborts the connection on ping-stream exhaustion.** Its
     connection-monitor pings every 10 s with one outbound stream per
     protocol; the still-half-open first ping stream made ping #2 throw
     `TooManyOutboundProtocolStreamsError`, which tears down the whole
     connection (RST all streams + GO_AWAY).
- **Fix:** c-libp2p v2 yamux honors FIN/RST on WINDOW_UPDATE (and RST on any
  frame), and a `fin_sent` flag makes `stream_close` always send our FIN
  unless we already did (or the peer RST). go-yamux interop unaffected (its
  DATA+FIN path is unchanged).
- **Regression gate:** `test_helia_interop.sh` Test 3 (survive
  `PERSIST_MIN_SECS`=25 s — two ping intervals — after RESERVE; hard gate,
  runs in CI).

### JS-initiated ping streams: echo lost to a FIN race

- **Was:** `@libp2p/ping` against the c-ipfs TCP listener returned 0-1 of 3
  pongs (flaky); kubo-initiated ping was unaffected.
- **Root cause (found 2026-12-01):** `@libp2p/ping` sends its 32 bytes and
  immediately closes the stream's write side (FIN) while still expecting the
  echo — standard yamux half-close. The v2 reader routes the payload, then
  processes the FIN and sets `ctx->closed`; `yamux_stream_write` treated
  `closed` as full-close and refused the echo whenever the reader thread won
  the race against the ping-handler thread. The echo frame never left, JS
  saw "transport closed with empty read buffer", ping timed out.
- **Fix:** c-libp2p v2 `yamux_stream_write` now gates on `fin_sent` (we sent
  FIN, or the peer RST) instead of `closed` (peer FIN = read-side EOF only).
  Writes after a peer FIN are legal yamux and required by half-close
  semantics.
- **Regression gate:** `helia/compat-suite.js` (via
  `test_helia_interop.sh` Test 6) — ping x3, a 25-stream sequential FIN
  storm, and 10 concurrent raw ping streams must all pass.

### Autorelay session-loss re-reserve (Helia 30s idle close -> 204 NO_RESERVATION)

- **Was:** `test_helia_interop.sh` Test 2–4 passed (RESERVE + 25s persistence +
  ping), then Test 5 (`swarm connect <relay>/p2p-circuit/p2p/<A>`) failed with
  Helia `STATUS_NO_RESERVATION (204)` when B dialed at ~42s.
- **Root cause (found 2026-12-11):** Helia closed the reserved connection at
  ~30s (`reader exiting for session ...; dropping cached session`). The
  autorelay refresh loop only slept 30s per tick and skipped any relay whose
  reservation was younger than 90s (`AUTORELAY_REFRESH_AFTER_SECONDS`), so A
  never re-dialed/re-reserved between 30s and 90s.
- **Fix:** `ipfs_relay_autorelay_thread` (`core/relay.c`) now checks
  `autorelay_session_alive()` (`ipfs_v2_dial_session_find` +
  `libp2p_yamux_session_is_closed`) every tick (default 5s,
  `IPFS_AUTORELAY_TICK_SECS` overrides) and immediately re-reserves when the
  cached relay session is gone or the 90s TTL is due.
- **JS peer-store v3 note (`helia/compat-suite.js`):** `@libp2p/peer-store`
  v12 (`to-peer-pb.js`) deletes `Peer.publicKey` for non-RSA peers because the
  key is embedded in `peer.id.publicKey`; the identify public-key check reads
  `peer.id?.publicKey ?? peer.publicKey` (fails for Kubo too otherwise).
- **Regression gate:** `STRICT=1 ./test/scripts/test_helia_interop.sh` —
  Test 5 (circuit-dial via Helia + DCUtR direct upgrade) and Test 6
  (`compat-suite.js`) pass.

## Test matrix

| Pair | Script | CI |
|---|---|---|
| c-ipfs → Helia: v2 dial probe (noise+yamux+multistream) | `test/scripts/test_helia_interop.sh` Test 1 | `helia-interop.yml` |
| c-ipfs → Helia: autorelay RESERVE (circuit relay v2 client) | `test/scripts/test_helia_interop.sh` Test 2 | `helia-interop.yml` |
| c-ipfs → Helia: connection persistence (25s, two ping intervals) | `test/scripts/test_helia_interop.sh` Test 3 | `helia-interop.yml` |
| c-ipfs as relay server ← kubo reserver/dialer | `test/scripts/test_kubo_relay.sh` | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs as reserver → c-ipfs relay, kubo dials through | `test/scripts/test_cipfs_relay_client.sh` | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs ↔ kubo: noise / swarm connect / QUIC / ipns-pubsub | `test/scripts/test_kubo_*.sh` | `kubo-interop.yml` |
| c-libnostr ↔ nostr-tools (JS): NIP-01 sign/verify round-trip | `test/scripts/test_nostr_interop.sh` | `helia-interop.yml` |
| c-ipfs ← kubo: data layer (file/dir/chunked/dag-cbor fetch, byte-exact) | `test/scripts/test_kubo_dag.sh` | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs vs kubo: importer CID parity (single-block exact) | `test/scripts/test_cid_parity.sh` (`STRICT_PARITY=1` gates known-gaps) | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs ↔ kubo: WebSocket listener + dial (both directions) | `test/scripts/test_kubo_ws.sh` | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs ↔ kubo: gossipsub pub/sub both directions (signed publishes) | `test/scripts/test_kubo_pubsub.sh` | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs ← public network: gh-pages manifest CIDs (self-verifying sha256) | `test/scripts/test_public_fetch.sh` | `helia-interop.yml` (public-fetch job) |
| c-libp2p ↔ libp2p-js: subsystem suite (identify/ping/FIN-storm/mux) | `helia/compat-suite.js` (via `test_helia_interop.sh` Test 6) | `helia-interop.yml` |
| `cipfs` ↔ rust-libp2p 0.54: tcp+noise+yamux dial, identify (Ed25519 pubkey + binary addrs), ping, gossipsub both directions | `rust/cipfs/tests/wire_oracle.rs` (`make rust-test`) | `rust.yml` |

Local entry points: `make test-helia`, `make helia-serve`, `make helia`.

## Port allocations (local runs)

Other IPFS dev may be running on this machine (IPFS Desktop holds
4001/4002/5001/8080). The interop scripts claim these ranges — keep new
scripts inside them and out of everyone else's way:

| range | used by |
|---|---|
| 4111–4222 | `test_kubo_interop.sh`, `test_kubo_swarm_connect.sh`, `test_kubo_noise_handshake.sh`, `test_kubo_quic_dial.sh`, `test_kubo_ipns_pubsub.sh` (5113/5115/8193/8195 for APIs/gateways) |
| 4405–4407, 5511–5512, 5119, 8391–8399 | `test_kubo_relay.sh`, `test_cipfs_relay_client.sh` |
| 4501–4502, 8080 | helia harness defaults (`make helia-serve`) — 4501/4502 moved off IPFS Desktop's 4001/4002 |
| 4611–4616 | `test_helia_interop.sh` (isolated; never collides with a running harness) |

`test_nostr_interop.sh` uses no ports (pure crypto round-trip).
