# PLAN_GNOSTR_MIGRATION — gnostr on c-ipfs as the single P2P/IPFS stack

**Directive (designer, 2026-12-10):** just as `gnostr-pool` is migrating to
`cipfs`, `/Users/Shared/github/gnostr` must migrate so that **c-ipfs is the
single source of truth and implementation of libp2p/IPFS functionality**.

`gnostr` keeps what it owns (Nostr protocol/types, git workflows, ratatui
TUIs, `asyncgit`, Blossom/PKARR/Tor helpers) and stops carrying its own
`rust-libp2p` 0.54 stack and `vendor/ipfs` Go/Kubo FFI.

## Current state (audited 2026-12-10)

`gnostr` has **three** distinct coupling points to libp2p/IPFS:

### 1. Embedded IPFS node (`kubo-ffi` -> `cipfs`) — smallest, ready now

Four files wrap `kubo_ffi::{self, Node}` behind `#[cfg(feature = "ipfs")]`:

| `gnostr` file | `kubo_ffi` calls used | `cipfs` equivalent (`rust/cipfs`) |
|---|---|---|
| `p2p/src/ipfs.rs` | `init_repo`, `Node::start(repo, online)`, `start_gateway("/ip4/127.0.0.1/tcp/0")` | `cipfs::init_repo` / `init_repo_with_config`, `Node::start`, `start_gateway` (`tcp/0` segfault fixed in `v0.4.17`, commit `2439230`) |
| `p2p/src/ipfs_bridge.rs` | `peer_id`, `listening_addrs`, `swarm_peers`, `connect`, `unixfs_add_bytes`, `unixfs_cat` | Same method names on `cipfs::Node` (`IpfsNode`); plus `pubsub` (`publish`/`subscribe`) |
| `relay/src/ipfs.rs` | Identical `IpfsState` wrapper to `p2p/src/ipfs.rs` | Replace both with one shared `gnostr-types`/`gnostr-p2p` `IpfsState` backed by `cipfs` (delete the duplicate) |
| `asyncgit/src/lib/ipfs.rs` | `init_repo`, `Node::start`, `start_gateway`, `unixfs_add_bytes` | `cipfs::Node` (share one process-wide node instead of starting a node per `add_bytes` call) |

**Immediate win:** `cipfs` is a drop-in replacement for this seam. In
`gnostr-pool` the identical wrapper swapped with ~1:1 method parity; the only
workarounds `gnostr-pool` needed (`tcp/0` segfault, order-sensitive config
reader) are already fixed in `c-ipfs` `0.4.17`.

### 2. Git remote helper (`git-helpers/src/ipfs_backend.rs`) — MFS API gap

`gnostr`'s `git-remote-ipfs` stores bundles + `refs.json` in **Kubo MFS** via
HTTP RPC:

- `POST /api/v0/files/read?arg=/git/<repo>/refs.json`
- `POST /api/v0/files/write?arg=...&create=true&truncate=true&parents=true`

`c-ipfs` does **not** implement `/api/v0/files/*` (MFS) today. Two options:

- **Option A (recommended): port `c-ipfs`'s `cmd/git-remote-ipfs` engine.**
  Our Rust `git-remote-ipfs` (`rust/cipfs/src/git_remote_engine.rs`) already
  does bundle + manifest over content-addressed blocks / CAR / IPNS with
  `cipfs`, and passes same-machine + multi-machine clone/push/republish gates
  (`make mm-git`). Point `gnostr`'s `IpfsRemote` at that engine (or shell out
  to the `git-remote-ipfs` binary).
- **Option B: implement minimal MFS in `c-ipfs`.** Add `files/mkdir`,
  `files/write`, `files/read`, `files/stat`, `files/ls`, `files/rm` over a
  UnixFS directory root stored in the repo config/datastore. More Kubo CLI
  surface, useful beyond `gnostr`, but larger than Option A.

### 3. Native P2P swarm (`rust-libp2p` 0.54 -> `cipfs`) — phased strangler

`gnostr-p2p`, `gnostr-chat`, `gnostr-crawler`, and `gnostr-bins` depend on
`libp2p = "0.54.1"` with `full` + QUIC/TLS/WebTransport/WebRTC/Tor. Protocols
actually exercised (from `p2p/AGENTS.md`, `chat/AGENTS.md`, `p2p/src/`):

| Capability in `gnostr` | Where used | `c-ipfs` status (`0.4.17`) | Migration action |
|---|---|---|---|
| TCP + Noise + Yamux, Identify, Ping | `p2p`, `chat` | Shipped, interop-tested vs Kubo/Helia/rust-libp2p | Route through `cipfs::Node` (`connect`, `ping`, `listening_addrs`, `swarm_peers`) |
| Gossipsub (chat, presence, CID announce, relay buckets, clock alerts) | `chat`, `crawler_broadcast`, `git_publisher`, `time` | Shipped (wire-routed FFI + HTTP + mesh gates); 1s heartbeat, message-id over `data` | Map `ChatSession` send/subscribe to `cipfs` pubsub; keep `Msg` JSON wire format |
| Kademlia DHT (`/ipfs/kad/1.0.0`) + provider records | `p2p` lookup, `git_publisher` | Hybrid routing + Nostr kind-1065 provider records shipped; full DHT server partial | Audit `LookupClient` / `git_publisher` DHT calls against FFI; add missing `dht_find_peer`/`dht_provide` wrappers |
| Circuit relay v2 + DCUtR + AutoNAT | `chat` (`LocalP2pRelayService`), `p2p` | Relay client + autorelay + DCUtR shipped; embedded relay-server service in-process needs an FFI entry point | Expose `ipfs_ffi_node_relay_*` or run `c-ipfs` daemon as the local relay |
| mDNS | `p2p`, `chat` | Shipped (`Discovery.MDNS`) | Config toggle via `init_repo_with_config` |
| Rendezvous | `p2p` | Not implemented in `c-ipfs` | Replace with NIP-65/10002 + kind-1065 discovery or implement rendezvous protocol in `c-libp2p` |
| `fractal_ip*` custom QUIC request/response (`p2p/src/fractal/`) | `p2p` experiments | Custom libp2p protocols not in `c-ipfs` | Keep behind `gnostr-p2p` `rust-libp2p` feature until ported to a `c-libp2p` stream handler (`/gnostr/fractal/1.0.0`) |
| Tor (`arti-client`) | `p2p`, `chat`, `git-remote-tor` | Out of scope for `c-ipfs` core | Keep in `gnostr` as a Blossom/HTTP proxy layer, decoupled from `gnostr-p2p` swarm |
| Browser WASM (`wasm-bindgen`, WebTransport/WebRTC) | `gnostr-js`, `web` | `c-ipfs` is native C; browser plan is a separate WASM track (see `PLAN_CRAWL_WASM.md`) | Gate `gnostr-p2p`'s `js` feature off the native `cipfs` backend |

## Phased execution plan

- **Phase 0 — Baseline gate in `gnostr` (no behavior change):**
  Inventory every `libp2p::` and `kubo_ffi::` call site
  (`rg 'libp2p::|kubo_ffi' --type rust`) and record which binaries/features
  (`chat`, `p2p`, `crawler`, `relay`, `git-remote-ipfs`, `web`) CI actually
  builds and tests. Add a `cipfs-backend` CI job skeleton.
- **Phase 1 — Swap `kubo-ffi` -> `cipfs` (`ipfs` feature):**
  - Add `cipfs = "0.4.17"` (path override for local dev) to
    `p2p/Cargo.toml`, `relay/Cargo.toml`, `asyncgit/Cargo.toml`.
  - Replace the four `ipfs.rs` wrappers with `cipfs`; delete the duplicated
    `IpfsState` in `relay/src/ipfs.rs` in favor of one shared type.
  - Un-ignore `p2p/src/ipfs_bridge.rs::block_roundtrip_interop` (no Go
    toolchain needed anymore) and add a `tcp/0` ephemeral-port start test.
  - Switch `git-helpers/src/ipfs_backend.rs` to `git_remote_engine` (Option A)
    or gate it on MFS (Option B).
  - **Exit gate:** `cargo test -p gnostr-p2p --features ipfs`,
    `cargo test -p gnostr-relay --features ipfs`, and
    `cargo test -p gnostr-asyncgit --features ipfs` pass with zero
    `kubo-ffi` / Go build; remove `vendor/ipfs` once green.
- **Phase 2 — Chat + gossipsub on `cipfs`:**
  - Introduce a `ChatTransport` trait in `gnostr-chat` with two impls:
    `CipfsTransport` (default) and `Libp2pTransport` (legacy feature flag for
    A/B interop).
  - Wire `ChatSession::connect(topic)` -> `cipfs::Node` pubsub subscribe,
    `send_text` -> `publish`, peer readiness -> `swarm_peers` + pubsub peers.
  - **Exit gate:** cross-impl interop test — `gnostr-chat` (`cipfs`) ↔
    `c-ipfs pubsub` ↔ `gnostr-chat` (legacy `rust-libp2p`) exchange messages
    on the same topic, plus BPro ↔ M1 multi-machine run.
- **Phase 3 — `gnostr-p2p` behaviours on `cipfs`:**
  - Map `PeerPresence`, `crawler_broadcast`, `git_publisher`, and BFT
    `time.rs` gossip topics to `cipfs` pubsub.
  - Map peer lookup/bootstrap to `cipfs` connect + DHT/Nostr provider
    records; decide rendezvous replacement (Nostr kind-10002/1065 vs
    `c-libp2p` rendezvous).
  - **Exit gate:** presence + CID announce + relay bucket gossip pass between
    `gnostr` (`cipfs`) and `c-ipfs` nodes; `vendor/ipfs` and default
    `rust-libp2p` dependency removed from `gnostr-p2p`, `gnostr-chat`,
    `gnostr-relay`, `asyncgit`.
- **Phase 4 — Custom protocols + cleanup:**
  - Port `/gnostr/fractal/*` to `c-libp2p` stream handlers (or retire the
    experimental `fractal` feature).
  - Keep `arti-client` Tor strictly in the HTTP/Blossom helper layer.
  - Update `gnostr/AGENTS.md`, `p2p/AGENTS.md`, `chat/AGENTS.md` so `c-ipfs`
    is documented as the sole P2P/IPFS implementation.

## Upstream (`c-ipfs`) asks surfaced by this audit

1. **`/api/v0/files/*` (MFS)** — only needed if we choose Option B for
   `git-helpers`; Option A avoids it.
2. **In-process relay-server control** — `LocalP2pRelayService` in
   `gnostr-chat` needs either an FFI toggle for the relay-server behaviour or
   a documented sidecar pattern.
3. **Rendezvous** — not in `c-libp2p`; `gnostr-p2p` uses it for namespace
   discovery.
4. **DHT wrapper coverage** — verify `find_peer` / `provide` / `get_closest`
   FFI wrappers cover `LookupClient` and `git_publisher` before Phase 3.
