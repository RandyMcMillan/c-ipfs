# PLAN_FRACTAL_IPFS — gnostr's fractal XOR-parity repair on the hybrid stack

Status: research + design (2026-12-10).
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
  - all 3 present → verify each CID digest and verify `left XOR right ==
    parity`; reject on mismatch;
  - exactly 1 missing → fetch the other two, rebuild the missing bytes,
    and verify the rebuilt block against its CID before use;
  - 2 missing in the same sibling group → fall back to Bitswap/DHT/PIP
    fetch for the missing CIDs (no false reconstruction).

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

1. **Bitswap 1.2.0 presence semantics (next in queue):** honor
   `WANT_TYPE_HAVE` and emit `DONT_HAVE` on misses — the explicit-absence
   signal that both Bitswap clients and fractal repair need.
2. **DHT K-buckets + reprovide:** keeps parity/provider records alive on
   public networks.
3. **Phase F1 (codec + unit tests):** `ipld/fractal.c` packetize /
   reconstruct / verify with golden vectors (odd lengths, empty file,
   single leaf, 1 MiB multi-level tree, corrupted parity, missing 1 vs 2
   blocks) and `cipfs-codec.wasm` parity check.
4. **Phase F2 (CLI + CAR + gateway):** `c-ipfs add --fractal` / `cat`
   transparent repair + CAR export of parity DAGs.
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
