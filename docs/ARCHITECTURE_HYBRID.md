# c-ipfs hybrid architecture — C/FFI ↔ WASM and IPFS ↔ Nostr ↔ libp2p

Status: verified against `master` after `v0.5.1` (2026-12-10).
Sources of truth: `include/ipfs/ffi/ffi.h`, `ffi/ffi.c`, `wasm/Makefile`,
`wasm/exports.c`, `docs/nip-ipfs.md`, `docs/PLAN_RELAY_SWARM.md`.

## 1. One C core, two build shapes

Every binding wraps the same GNU99 C core. There are two ways to ship it:

- **`libipfs.a` / daemon (full node):** the whole stack — libp2p v2,
  bitswap, DHT, gossipsub, fsrepo/LMDB, UnixFS/CAR, HTTP RPC + gateway,
  Nostr relay/client/crawler, Blossom, ASMap, Bitcoin cadence.
- **`cipfs-codec.wasm` (Phase A codec kit):** a ~95 KiB Emscripten
  `wasm32` build of only the pure, deterministic codecs. No sockets, no
  threads, no OpenSSL/BoringSSL, no LMDB.

## 2. C/FFI (`libipfs.a`) ↔ WASM capability matrix

| Capability | C daemon / `libipfs.a` (`ipfs_ffi_*`) | WASM Phase A (`cipfs-codec.mjs`) |
|---|---|---|
| Version / build identity | `ipfs_ffi_version` | `version()` |
| Hashing | sha2-256, sha1, sha512, ripemd160, blake2/3 (via multihash/BoringSSL) | `sha256`, `multihashSha256`, `multihashUnwrap` (sha2-256) |
| Varint / multibase / multihash | full multicodec + multibase tables | varint; multibase `z`/`b`/`f`; sha2-256 multihash |
| CIDv0 / CIDv1 | parse, build, compare, multibase, raw/dag-pb/dag-cbor/json | `cidParse`, `cidBuild`, `cidFromBytes` (`Qm…`, `bafy…`, `/ipfs/<cid>`) |
| DAG-CBOR / DAG-JSON | canonical RFC 7049 §3.9 maps, tag-42 links, `ipfs dag put/get` | `dagJsonToCbor`, `cborToDagJson`, `cborDecode` (same `ipld/dag_json.c`) |
| DAG-PB / MerkleDAG | full node/link codec, bounded decode, traversal | `dagPbLinks` (link extraction) |
| UnixFS | files, chunked DAG-PB, directories, HAMT sharding (`unixfs/hamt.c`), symlinks, metadata | `unixfsInspect`, `unixfsFileBytes` (flat + chunked files; **no HAMT sharded dirs yet**) |
| Block store | flatfs + LMDB + sharded blockstore, GC, pins, persistence | `openStore()` — **in-memory only**, lost on page reload unless persisted by the host |
| CAR | v1 + v2 export/import, selective DAG extraction | `importCar` (CAR v1 reader, verifies sha2-256 per block) |
| Networking / libp2p | TCP + Noise + Yamux, QUIC (lsquic/BoringSSL), WS/WSS, relay-v2, DCUtR, AutoNAT, mDNS, identify, ping | **none** (Phase B/C) |
| Content routing / exchange | Kademlia DHT + RBSR, bitswap (wantlist/have/cancel), providers | **none** — host fetches CAR/blocks via HTTP gateway or JS |
| Pubsub | gossipsub v1.1 (signatures, strike/ban, prune/graft, mesh introspection) | **none** |
| Repo / config / API | fsrepo v18, `tcp/0`, loopback-guarded HTTP RPC + gateway, static mounts, DNSLink/IPNS | **none** |
| Nostr | NIP-01/04/11/44/50/59/65/66/77, secp256k1 Schnorr, relay server + client + crawler, PIP transfer kinds | **none** (ASMap only; no secp256k1 in Phase A) |
| ASMap | crawler ASN catalog, Team Cymru DNS, Bitcoin Core `asmap.raw` codec | `asmapNew`, `asmapDecodeRaw`, `asmapLookup`, `asmapEncodeRaw` |
| Git | `git init/clone/open/head` FFI + `git-remote-ipfs` / `git-remote-ipns` (C and Rust) | **none** (planned via GRASP/gateway + JS/WASM git) |

### WASM Phase A hard limits (by construction)

- **Memory:** 16 MiB initial linear memory (`INITIAL_MEMORY=16777216`),
  `ALLOW_MEMORY_GROWTH=1`. The practical ceiling is the browser tab's WASM
  memory cap (typically 2–4 GiB) and per-copy `malloc` buffers for CAR
  import/export. Multi-GB CARs belong in the daemon/FFI, not Phase A.
- **Storage:** `openStore()` is a JS/WASM in-memory map. It does not write
  to IndexedDB/OPFS unless the host application persists the bytes.
- **Codecs:** sha2-256 only for multihash verification; no HAMT directory
  walk, no IPNS record verification, no Nostr event signing yet.
- **Determinism:** identical inputs produce byte-identical DAG-CBOR/CIDs
  across C, WASM, and JS (gated by `helia/wasm-codec-test.mjs`).

### FFI (`libipfs.a`) embedder limits (hard-won)

- **C++ archive:** BoringSSL is C++; link `-lc++` (macOS) or `-lstdc++`
  (Linux) plus `-lpthread -lresolv -lm -lcurl -lz` and the macOS frameworks
  listed in `docs/EMBEDDING.md`.
- **Ownership:** strings returned as `char*` must be freed with
  `ipfs_ffi_free_string`; byte buffers with `ipfs_ffi_free_buffer`.
- **Threading:** calls are synchronous and block the calling thread.
  One process can host N nodes, but callbacks/stream polling
  (`ipfs_ffi_pubsub_next`) should run on a dedicated thread/task.
- **Ports:** swarm sockets set `SO_REUSEPORT`. Never reuse a fixed swarm
  port across test/embedded nodes on one host — pass `/tcp/0` via
  `ipfs_ffi_init_repo_with_config` and read the bound port from
  `ipfs_ffi_node_listening_addrs`.
- **HTTP RPC guard:** `ipfs_ffi_node_start_api` refuses non-loopback binds
  unless `IPFS_FFI_ALLOW_NON_LOOPBACK_API=1` (the RPC is writable).
- **Logs:** protocol INFO logs go to C stdio unless redirected or bound to
  `libp2p_v2_logger_set_stream`; `ipfs_ffi_get_logs` drains a
  process-global ring (not per-node).
- **Stack:** `struct NostrEvent` embeds ~2.2 MB of tags by value; do not
  place it on small worker stacks or recurse through `ipfs_nostr`.

## 3. The hybrid protocol: IPFS ↔ Nostr ↔ libp2p ↔ IPFS

The design rule: **IPFS identifies and moves bytes; libp2p connects peers
and exchanges blocks/messages; Nostr carries signed identity, discovery,
policy, and small control messages.** No layer re-implements another's job.

```text
                 ┌──────────────────────────────────────────────┐
                 │                c-ipfs node                   │
                 │                                              │
  Nostr relays   │  ┌────────────┐   signed kinds   ┌────────┐  │
  (NIP-01/77) ◄──┼──┤ Nostr plane├──────────────────►│ Policy │  │
  wss://…        │  │ client +   │  1064/1065/1066/ │ /trust │  │
                 │  │ relay+crawl│  1067, 30617/18  └───┬────┘  │
                 │  └─────┬──────┘                       │       │
                 │        │ CAR snapshots / negentropy   │ CIDs, │
                 │        ▼                              ▼ peers │
                 │  ┌────────────┐   want/have   ┌──────────────┐ │
  HTTP/S          │  │ IPFS state │◄─────────────►│ libp2p plane │ │
  gateway/Blossom◄┼──┤ CAR/UnixFS │   bitswap     │ v2 Noise/    │ │
  /ipfs/<cid>/…   │  │ DAG store  │   DHT/RBSR    │ Yamux/QUIC/  │ │
                 │  └────────────┘   gossipsub   │ WSS/DCUtR    │ │
                 │        ▲                      └──────┬───────┘ │
                 └────────┼─────────────────────────────┼─────────┘
                          │                             │
                          └────────► remote c-ipfs / Kubo / Helia
```

### Plane A — libp2p: reachability and verified byte transfer

- **Transports:** TCP + Noise + Yamux, QUIC, WebSocket/WSS; circuit relay
  v2 + DCUtR hole punching; AutoNAT reachability; mDNS on LAN.
- **Block exchange:** Bitswap moves raw blocks by CID. CIDv1 multihash
  digests and bare 32-byte sha2-256 digests compare equal
  (`ipfs_cid_compare`), so v1 wants wake on arrival.
- **Pubsub:** Gossipsub v1.1 carries real-time messages (chat, watch
  announcements, ops/debug bus) with peer signatures and strike/ban.

### Plane B — IPFS: self-certifying state

- **Content addressing:** every file, directory, relay event log, crawler
  catalog, and ASMap table can be exported as a CAR v1 whose root CID
  commits to the entire DAG.
- **Verification:** a peer that receives a CAR or block from *any* source
  (bitswap, HTTP gateway, Nostr PIP slice, Blossom) verifies the sha2-256
  multihash against the CID. Transport trust is optional for public data.

### Plane C — Nostr: signed discovery, identity, and control

Defined in `docs/nip-ipfs.md`:

- **kind 1064 (`IPFS_CONTENT`):** announces a CID (plus optional `path`
  and `t` tags). Produced by `c-ipfswatch` and `nostr store-export`.
- **kind 1065 (`IPFS_PROVIDER`):** binds a Nostr pubkey to a libp2p peer
  ID (`peer` tag) and multiaddrs (`addr` tags) — an out-of-band,
  censorship-resistant adjunct to the IPFS DHT.
- **kind 1066 / 1067 (`IPFS_PIN_REQUEST` / `IPFS_PIN_CONFIRM`):** asks
  followers/relays to pin a CID and acknowledges the pin.
- **PIP kinds 39076–39082:** manifest, slices, attestation, ack, and
  quorum seal/join for moving small/medium payloads directly over Nostr
  relays when libp2p NAT traversal is unavailable.
- **NIP-34 (30617/30618/1617/1621/1630–1633/10317):** signed git repo
  identity, state, patches, issues/PRs, and GRASP server lists.
- **NIP-77 (Negentropy):** set-reconciliation of relay event stores before
  exchanging only missing events; store snapshots ride CARs over IPFS.

### End-to-end flows (what is live vs planned)

1. **Watch → announce → fetch (live):** `c-ipfswatch` adds a changed file
   to IPFS, publishes a signed kind 1064 with the CID, and a follower
   resolves the CID via bitswap (or gateway) and verifies the digest.
2. **Relay swarm shared state (live):** relay A exports its event store as
   a CAR, announces the root CID (1064), and relay B fetches/imports it;
   NIP-77 Negentropy fills in live deltas.
3. **Blossom pin-on-fetch CDN (live):** a Blossom GET on a raw-block miss
   pulls the block over Bitswap, pins it locally, and serves it — every
   consumer becomes a replica.
4. **Nostr-only fallback transfer (live for PIP verbs; gift-wrap ops live):**
   when a peer is behind an unreachable NAT, PIP slices carry sha256- and
   CID-verified chunks through ordinary Nostr relays.
5. **Hybrid chat + git forge (planned):** `docs/PLAN_HYBRID_CHAT.md` and
   `docs/PLAN_GIT_FORGES.md` unify gossipsub rooms, Nostr timelines, and
   GRASP/NIP-34 git hosting on the same node identity.

### Trust boundaries

- **Public IPFS blocks:** trusted *only* by their CID digest, never by
  which peer or gateway served them.
- **Nostr events:** trusted by Schnorr signature + kind/tag schema;
  relays are untrusted transport and may drop or shadow-ban events.
- **Writable HTTP RPC:** loopback-only by default; exposing it remotely
  requires an explicit opt-in and an authenticating reverse proxy.
- **Blossom writes/deletes:** require a kind 24242 `Authorization: Nostr`
  token bound to the HTTP verb and blob sha256.
