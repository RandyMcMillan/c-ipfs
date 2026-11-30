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

## Known cross-implementation gaps

### Helia drops the c-ipfs connection ~13 s after RESERVE

- **Symptom:** after a successful autorelay RESERVE against Helia, the JS side
  closes the connection (yamux RST + GO_AWAY) roughly 13 s later; the
  reservation stays recorded on Helia but without a live connection, inbound
  relay routing cannot work yet.
- **Observed in:** `test/scripts/test_helia_interop.sh` Test 3 — prints
  `WARN: KNOWN-GAP connection to Helia dropped ~Ns after reserve`; run with
  `STRICT=1` to make survival >= `PERSIST_MIN_SECS` (default 15) a hard
  failure. The CI workflow exposes this as the `strict_persistence` input —
  flip it on when this gap is fixed.
- **Hypotheses (unverified):** (a) JS libp2p's connection manager prunes the
  connection because c-ipfs sends no traffic after the reserve (no yamux
  keepalive/ping); (b) Helia's identify push to us is left unanswered and its
  service times out; (c) JS-yamux expects a WINDOW_UPDATE/keepalive cadence we
  never send on idle streams.
- **Not the cause:** the SYN-ACK wait (shim #1 fixed that; the reserve
  completes and the connection lives well past the 1 s deadline).

## Test matrix

| Pair | Script | CI |
|---|---|---|
| c-ipfs → Helia: v2 dial probe (noise+yamux+multistream) | `test/scripts/test_helia_interop.sh` Test 1 | `helia-interop.yml` |
| c-ipfs → Helia: autorelay RESERVE (circuit relay v2 client) | `test/scripts/test_helia_interop.sh` Test 2 | `helia-interop.yml` |
| c-ipfs → Helia: connection persistence (known gap) | `test/scripts/test_helia_interop.sh` Test 3 (`STRICT=1` to gate) | `helia-interop.yml` (`strict_persistence`) |
| c-ipfs as relay server ← kubo reserver/dialer | `test/scripts/test_kubo_relay.sh` | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs as reserver → c-ipfs relay, kubo dials through | `test/scripts/test_cipfs_relay_client.sh` | `helia-interop.yml` (kubo-relay-interop job) |
| c-ipfs ↔ kubo: noise / swarm connect / QUIC / ipns-pubsub | `test/scripts/test_kubo_*.sh` | `kubo-interop.yml` |
| c-libnostr ↔ nostr-tools (JS): NIP-01 sign/verify round-trip | `test/scripts/test_nostr_interop.sh` | `helia-interop.yml` |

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
