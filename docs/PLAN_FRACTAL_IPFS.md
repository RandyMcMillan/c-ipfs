# PLAN_FRACTAL_IPFS — gnostr's fractal XOR-parity repair on the hybrid stack

Wire/manifest specification: **`docs/FRACTAL_PROTOCOL.md`** (`c-ipfs-fractal/1`).

Status: Phase F1 shipped (`ipld/fractal.c`, `c-ipfs fractal packetize|reconstruct`,
unit vectors, and the 5-leg MM/MR mangled-git matrix
`test/scripts/test_fractal_parity_mm.sh`); Phase F2/F3 planned (2026-12-10).
Reference implementation reviewed: `../gnostr/p2p/src/fractal/` (`mod.rs`,
`fractal_ip_core.rs`, `fractal_ip_core_v2.rs`, `fractal_ip.rs`,
`fractal_ip_v2.rs`) and `../gnostr/types/src/utils/protocol_slice_v2.rs`.

## 1. What gnostr's `fractal/` actually does

Despite the name, it is not a new IP layer or consensus protocol — it is a
**binary XOR-parity erasure tree with a self-verifying manifest and a
repair request/response protocol**:

1. **Fractal binary tree (`walk_slice_v2`):** recursively split a payload
   in half (`half = len / 2`) until `len <= MAX_LEAF_PAYLOAD_V2`. Every
   internal node emits three frames:
   - `<id>.0` — left half (`offset .. offset+half`)
   - `<id>.1` — right half (`offset+half .. offset+len`)
   - `<id>.P` — `left XOR right` (`calculate_parity`)
2. **1-of-2 local repair:** any two of `{left, right, parity}` reconstruct
   the third (`missing = present XOR parity`), turning a single lost or
   corrupted block in a pair into zero network refetches.
3. **Self-verifying manifest v2:** every slice (data and parity) carries
   `{id, offset, len, sha256}`; byte order comes from `offset`, never
   `seq_num`. Ingest rejects unknown ids, length mismatches, and sha256
   mismatches.
4. **Repair RPC:** `/fractal/repair/1.1.0/postcard` (production) and
   `/fractal/repair/2.0.0/json` (debug), returning
   `Result<ProtocolSliceV2, String>` with **explicit absence**
   (`Err("not held: <id>")` instead of v1's ambiguous empty placeholder).
5. **Git verification:** reconstructed repositories must pass
   `git fsck --strict` before clone/HEAD/clean-tree checks.

## 2. How it fits the c-ipfs hybrid protocol (IPFS ↔ libp2p ↔ Nostr)

Every piece of `fractal/` has a native, already-deployed equivalent in
c-ipfs — we should adopt the **erasure-tree idea**, not a parallel wire
stack:

| `gnostr fractal` concept | Native c-ipfs / hybrid equivalent |
|---|---|
| Slice `sha256` + id | **CIDv1 `raw`** (`0x01 0x55 0x12 0x20 <sha256>`) — self-verifying on arrival in Bitswap, gateway, CAR, and WASM |
| `.0` / `.1` / `.P` string-suffix typing | **Explicit DAG-CBOR node** (`ipld/dag_cbor.c`): `{left: {"/": cid}, right: {"/": cid}, parity: {"/": cid}, offset: n, length: n}` — no `*.P` filename collision |
| `ManifestEntry { id, offset, len, sha256 }` | Canonical **DAG-CBOR manifest** (same codec as `ipfs dag put/get` and `cipfs-codec.wasm`); its root CID commits to every slice |
| `/fractal/repair/*` request/response | **Bitswap 1.2.0** want/have/`DONT_HAVE` over Noise/Yamux/QUIC — no postcard codec or new stream protocol |
| `Err("not held: <id>")` explicit absence | Bitswap **`DONT_HAVE` block-presence** + `WANT_TYPE_HAVE` (see §4 dependency) |
| Git `fsck --strict` after reconstruction | Post-reconstruction gate for GRASP/NIP-34 repo snapshots (`docs/PLAN_GIT_FORGES.md`) |
| Relay-only delivery (no libp2p path) | **PIP kinds 39078/39079** (`PIP_MANIFEST` / `PIP_SLICE`) + kind **1064** root announcement + **1065** provider binding |
| ASN-aware replica placement | Crawler **ASMap** (`nostr/asmap.c`) places `left`, `right`, `parity` in distinct ASNs |

### Why XOR parity matters for our relay swarm and NAT scenarios

- **Sparse swarm loss:** in a small relay/seed swarm (e.g. BPro + M1 +
  `syd1`), losing 1 of 3 blocks currently stalls a `cat` until Bitswap
  times out or finds another provider. With 2-of-3 XOR parity, any single
  missing block is rebuilt locally in microseconds.
- **Nostr-only fallback:** when a peer is reachable only via Nostr relays,
  PIP slices can carry parity frames so a client that receives any 2 of 3
  frames never needs a second round trip.
- **Gateway/CDN resilience:** a Blossom/gateway edge that holds a partial
  CAR can still serve full content if it holds at least 2 of every 3
  sibling group.

## 3. Proposed design (zero new dependencies)

### 3.1 DAG-CBOR parity node (`ipld/fractal.c`, later phase)

Canonical DAG-CBOR map (sorted keys per RFC 7049 §3.9):

```json
{
  "alg": "xor2",
  "left": { "/": "bafy…" },
  "right": { "/": "bafy…" },
  "parity": { "/": "bafy…" },
  "length": 1048576,
  "offset": 0
}
```

- Leaves are CIDv1 `raw` blocks (up to a configurable MTU-safe leaf size).
- Internal nodes link `left`, `right`, and `parity = left_bytes XOR
  right_bytes` (padded on the right with zeros to `max(len(left),
  len(right))`; `length` records the unpadded span so odd splits and
  trailing bytes reconstruct exactly).
- Reconstruction rules:
  - `left` and `right` present → assemble the parent from `left || right`
    and verify its digest (parity is not required when both children
    survive);
  - exactly 1 of `{left, right, parity}` missing (or digest-rejected) →
    XOR the other two (zero-padding the shorter child to
    `max(len(left), len(right))`), verify the zero-padding tail and the
    rebuilt block's digest over its unpadded logical length before use;
  - 2 missing in the same sibling group with no surviving ancestor
    parity path → fetch from Bitswap/DHT/PIP (no false reconstruction).

### 3.2 Hybrid announcement & repair flow

1. **Publish:** `c-ipfs add --fractal <path>` (future verb) packetizes the
   file/directory, stores leaves + parity blocks, writes the DAG-CBOR
   root manifest, and announces the root CID as NIP-IPFS kind **1064**
   (`["ipfs", "<root-cid>"]`, `["t", "fractal"]`, `["alg", "xor2"]`).
2. **Discover:** followers find the root via Nostr (kind 1064 / NIP-50)
   and provider multiaddrs via kind **1065**, the DHT, or crawler ASMap.
3. **Fetch + repair:** Bitswap requests missing CIDs; peers that lack a
   CID answer `DONT_HAVE` immediately (instead of silence). If one member
   of a sibling group is unavailable, the client reconstructs it from the
   other two and verifies the CID digest.
4. **Relay-only fallback:** when no libp2p path exists, PIP `39078`
   carries the manifest and `39079` carries data/parity slices; any 2-of-3
   per group suffices.
5. **Git repos:** reconstructed git snapshots must pass `git fsck
   --strict` before being served over GRASP or `git-remote-ipfs`.

## 4. Sequencing and what we deliberately skip

Dependencies in priority order (protocol correctness first):

1. **Bitswap 1.2.0 presence semantics (shipped `60f8d41`):**
   `WANT_TYPE_HAVE` is answered with `BlockPresence{HAVE/DONT_HAVE}`
   (never payload), `sendDontHave=1` emits `DONT_HAVE` on misses, and an
   inbound `HAVE` no longer drops a `WANT_TYPE_BLOCK` want.
2. **DHT reprovide + bootstrap hygiene (shipped `bad1f55`):**
   `ipfs_routing_kademlia_reprovide` only re-announces self-owned
   provider records, `ipfs_routing_kademlia_bootstrap` delegates to
   `ipfs_routing_online_bootstrap`, and the logger is NULL-safe before
   init. (Full Kademlia K-bucket routing table remains open.)
3. **Phase F1 (shipped):** `ipld/fractal.c` implements post-order
   binary `xor2` packetization (`ipfs_fractal_packetize`), bottom-up
   SHA-256-verified repair (`ipfs_fractal_repair`), strict `jsmn`
   manifest v1 JSON (`ipfs_fractal_manifest_to_json` /
   `ipfs_fractal_manifest_from_json`), and `c-ipfs fractal
   packetize|reconstruct`. Defaults: 64 KiB leaves (`--leaf-size`,
   64 B–16 MiB), `alg = "xor2"`, `version = 1`, `root_id = "r"`.
   Golden/edge vectors cover sizes 0, 1, 63, 64, 65, 1003, 65536,
   100003, 524288, JSON round-trip, 1-of-2 drop repair, bit-flip repair,
   odd-split `stored_length` verification, and unrecoverable loss.
   `test/scripts/test_fractal_parity_mm.sh` runs a 5-leg MM/MR mangled
   git-bundle matrix (Darwin arm64, native Linux x86_64, cross-machine
   HTTP gateway slices, Nostr kind 39079 slice exchange, and an
   unrecoverable negative control), requiring `git fsck --strict` and
   exact `HEAD` equality on every positive leg.

   **Nested-parity resilience property:** in a balanced `xor2` tree,
   `parent_parity = L XOR R`, so losing *both* children of one sibling
   pair is still recoverable offline whenever the parent parity (or the
   other subtree + parent parity) survives — repair rebuilds the missing
   child bottom-up and verifies it against `stored_length`. A group is
   unrecoverable offline only when fewer than 2 slices are available
   across its covering sibling/ancestor groups (e.g. only 1 slice left
   in the whole tree).

   Manifest v1 JSON stores slices under `slices/` by `<id>.bin` (leaves
   and parity only on disk; internal nodes carry SHA-256 + byte span).
   Phase F2 will add the content-addressed DAG-CBOR manifest form
   (§3.1) so slices are CIDv1 `raw` blocks inside Bitswap/CAR.
4. **Phase F2 (CLI + CAR + gateway):** `c-ipfs add --fractal` / `cat`
   transparent repair, DAG-CBOR parity nodes, and CAR export of parity
   DAGs + `cipfs-codec.wasm` parity check.
5. **Phase F3 (Nostr PIP + ASMap placement + git fsck gate):** PIP parity
   slices, ASN-diverse placement in the relay swarm, and `git fsck
   --strict` verification for reconstructed repos.

**Deliberately not adopted from `gnostr fractal/`:**
- **Postcard wire codec** (`/fractal/repair/1.1.0/postcard`): new C
  serialization dependency for no gain over Bitswap + DAG-CBOR.
- **`.P` string-suffix typing:** collides with legitimate filenames
  ending in `.P` (noted in `protocol_slice_v2.rs` itself); explicit CBOR
  fields avoid it.
- **`seq_num` ordering:** already superseded by `offset` in gnostr v2;
  CIDs + CBOR links make ordering intrinsic.
