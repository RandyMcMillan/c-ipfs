# Fractal XOR-Parity Protocol (`c-ipfs-fractal/1`)

Status: Phase F1 + WASM shipped (2026-12-11).
Implementation: `ipld/fractal.c`, `include/ipfs/ipld/fractal.h`,
`cmd/ipfs/fractal.c`, `wasm/exports.c`.
Gates: `test_fractal_*` (3 unit tests), `test/scripts/test_fractal_parity_mm.sh`
(5-leg MM/MR mangled git-bundle matrix), `test/scripts/test_wasm_codec.sh`
(Helia differential gate).

## 1. Purpose

Fractal turns any byte payload (file, CAR archive, git bundle, release
binary) into a post-order binary tree of leaves and XOR-parity slices. Any
single lost or mangled slice in a sibling group is rebuilt locally from the
other two **without a network round trip**, and every slice, rebuilt slice,
and assembled parent is verified against its SHA-256 before use.

Fractal does not define a new transport or consensus protocol. Slices are
ordinary self-certifying bytes carried over IPFS (Bitswap, HTTP gateway,
CAR, `ipfswatch`) and/or Nostr (PIP kinds 39078/39079, kind 1064/1065).

## 2. Tree construction

Given `leaf_size` (default `65536`, minimum `64`, maximum `16777216`):

1. Node `r` covers `[0, total_length)`.
2. If `len <= leaf_size`, the node is a **leaf** (`kind = 0`).
3. Otherwise split at `half = floor(len / 2)`:
   - `left` covers `half` bytes at `offset`;
   - `right` covers `len - half` bytes at `offset + half`;
   - `parity` (`kind = 1`) has `span = max(len(left), len(right))` bytes,
     computed as `parity[i] = left_padded[i] XOR right_padded[i]` where the
     shorter child is zero-padded on the right to `span`.
4. Slices are emitted in **post-order**: both children and the parity frame
   precede their parent node; `slices[slice_count - 1]` is `root_id = "r"`.

IDs are generated structurally (`r`, `r.0`, `r.1`, `r.P`, `r.0.0`, ...),
never from user filenames. Only leaves and parity frames are stored on disk
as `slices/<id>.bin`; internal nodes are reassembled from their children.

## 3. Manifest v1 JSON schema

Encoded by `ipfs_fractal_manifest_to_json` and strictly parsed by
`ipfs_fractal_manifest_from_json` (`jsmn`, depth/token bounded):

```json
{
  "version": 1,
  "alg": "xor2",
  "total_length": 200003,
  "leaf_size": 4096,
  "root_id": "r",
  "slices": [
    {
      "id": "r.0.0",
      "kind": 0,
      "offset": 0,
      "length": 2048,
      "stored_length": 2048,
      "sha256": "<64 lowercase hex chars>",
      "left": "",
      "right": "",
      "parity": ""
    }
  ]
}
```

Field rules:

- `kind`: `0` = leaf, `1` = parity. Internal nodes carry `left`, `right`,
  and `parity` ids (non-empty strings) and may have `kind = 0`.
- `offset` + `length` define the logical byte span in the original payload.
- `stored_length` is the byte length hashed in `sha256`. For leaves it
  equals `length`; for parity it equals `max(len(left), len(right))`.
- Unknown `version` or `alg != "xor2"` is rejected. Truncated JSON, invalid
  hex digests, dangling child/parity links, or `slice_count` over
  `IPFS_FRACTAL_MAX_SLICES` (1,000,000) are rejected.

## 4. Parity identification: explicit links, never `.P` suffix

`gnostr`'s `protocol_slice_v2.rs` derives parity membership from
`id.ends_with(".P")` (its own comment warns that a directory-walk root or
file named `*.P` is misclassified as parity).

**`c-ipfs-fractal/1` never parses `.P` (or any suffix) to classify a slice.**
Parity membership is determined exclusively by the explicit `left`, `right`,
and `parity` fields:

- A slice with a non-empty `parity` link is an internal node.
- A slice referenced by another node's `parity` field is a parity frame.
- A slice with empty `left`, `right`, and `parity` and `kind = 0` is a leaf.

The `.P` in generated ids (`r.0.P`) is a human-readable label only; a file
or payload named `anything.P` has no effect on parsing or repair.

## 5. Verification and repair rules

`ipfs_fractal_repair` runs in two stages:

1. **Verify / drop:** every present slice whose `data_len != stored_length`
   or whose SHA-256 mismatches is zeroed and marked absent. Missing slices
   stay absent.
2. **Bottom-up fixpoint:** because children precede parents in `slices[]`,
   forward passes repeat until no progress is made:
   - **Parent assembly:** if `left` and `right` are present and
     `len(left) + len(right) == length`, concatenate `left || right` and
     verify the parent SHA-256. **Parity is not required when both children
     survive.**
   - **2-of-3 XOR rebuild:** if exactly one of `{left, right, parity}` is
     absent, XOR the two present slices (zero-padding a shorter child to
     `span`). Verify both the zero-padding tail (`rebuilt[len..span) == 0`)
     and the SHA-256 over the missing slice's unpadded `stored_length`.

### Nested-parity resilience property

Because `parent_parity = L XOR R`, losing **both** children of one pair is
still recoverable offline whenever the parent parity (or the sibling
subtree plus parent parity) survives: the parent rebuilds the lost child
subtree as a block, and descendants can then be rebuilt or bypassed.

A group is **unrecoverable offline** only when fewer than 2 slices survive
across its covering sibling/ancestor groups (for example, only 1 slice
left in the entire tree). In that case `ipfs_fractal_repair` returns `0`,
`c-ipfs fractal reconstruct` exits non-zero, and **no output file is
written** (fail closed).

## 6. IPFS propagation

Every slice digest is directly usable as an IPFS content address:

- **CIDv1 `raw`:** `0x01 0x55 0x12 0x20 <32-byte sha256>` (base32
  `bafkrei...`). Any IPFS gateway or Bitswap peer returning bytes for that
  CID is verified by the same SHA-256 check.
- **Bitswap 1.2.0:** `WANT_TYPE_HAVE` + `DONT_HAVE` (`60f8d41`) gives
  explicit absence so a fetcher knows immediately to try another provider
  or repair from parity instead of stalling on a silent peer.
- **HTTP gateway:** `GET /ipfs/<slice-cid>` serves raw slice bytes with
  exact length (no DAG-PB probing; `2589bd3` / `1ea9043`).
- **CAR / `ipfswatch`:** `ipfswatch` can watch a packetized directory and
  add `manifest.json` + `slices/*.bin` to IPFS; followers resolve the
  announced CIDs and reconstruct locally.

## 7. Nostr syndication

Fractal rides the existing NIP-IPFS / PIP event kinds
(`docs/nip-ipfs.md`, `docs/ARCHITECTURE_HYBRID.md`):

- **Kind 1064 (`IPFS_CONTENT`):** announces the manifest CID with tags
  `["ipfs", "<manifest-cid>"]`, `["t", "fractal"]`, `["alg", "xor2"]`.
- **Kind 1065 (`IPFS_PROVIDER`):** binds the publisher's Nostr pubkey to
  its libp2p PeerID and dialable multiaddrs for Bitswap slice fetches.
- **Kind 39078 (PIP manifest):** carries the manifest JSON (or its CID)
  when the receiver is reachable only through Nostr relays.
- **Kind 39079 (PIP slice):** carries a base64 **base slice** payload with
  tags `["slice", "<id>"]` and `["sha256", "<hex>"]`. Only base slices —
  entries with `left == ""` and `stored_length <= leaf_size` (leaves and
  leaf-level parity frames) — are syndicated. Internal nodes and
  higher-level parity frames are rebuilt bottom-up by the post-order
  repair pass (§4) and MUST NOT be published as kind 39079 events (they
  exceed Nostr content limits and carry no additional information).
  Relays that index NIP-50 `search` (including our `c-ipfs` relay's
  raw-line match) can be queried by slice id; any 2-of-3 frames per group
  suffice to rebuild the third.

## 8. WASM (`cipfs-codec.wasm`)

`ipld/fractal.c` is compiled into `cipfs-codec.wasm` with no new
dependencies (`jsmn` + `sha256` shim in `wasm/exports.c`):

- `fractalPacketize(data: Uint8Array, leafSize?: number): CipfsFractal`
- `fractalFromJson(json: string | object): CipfsFractal`
- `CipfsFractal`: `manifest()`, `manifestJson()`, `getSlice(id)`,
  `setSlice(id, bytes)`, `repair()`, `free()`.

## 9. CLI

Packetize a file (writes `manifest.json` and `slices/*.bin`):

```bash
./main/ipfs fractal packetize ./release.tar.gz --out-dir ./pack --leaf-size 65536 --verbose
```

Reconstruct from surviving/mangled slices (writes output only if the root
SHA-256 verifies):

```bash
./main/ipfs fractal reconstruct ./pack/manifest.json --slices ./pack/slices --out ./release.tar.gz --verbose
```

`--verbose` (`-v`) prints the tree shape, per-slice load/verify results,
rejected digests, XOR rebuilds (`missing = a ^ b`), parent assemblies
(`node = left || right`), repair totals, and the final root digest to
stderr; stdout remains machine-readable JSON. On manifests with more than
32 slices (multi-MB payloads), the tree dump shows the top 3 levels and
per-event logs are capped (8 rejections, 16 load/repair events) while full
counts and the root SHA-256 are always printed.

## 10. Verification gates

- `test_fractal_packetize_repair_vectors`: sizes 0, 1, 63, 64, 65, 1003,
  65536, 100003, 524288 + JSON round-trip + 1-of-2 drop repair.
- `test_fractal_mangled_slice_and_unrecoverable_pair`: bit-flip repair,
  odd-split lost-parity vectors (`129/64`, `258/64`), 1-survivor negative
  control.
- `test_fractal_verbose_trace`: captures stderr and asserts tree dump,
  digest rejection, XOR rebuild, and `ROOT VERIFIED` lines.
- `test/scripts/test_fractal_parity_mm.sh`: 5-leg MM/MR mangled git-bundle
  matrix (Darwin arm64, native Linux x86_64 on `syd1`, cross-machine HTTP
  gateway slice recovery, Nostr kind 39079 slice exchange over
  `ws://209.38.92.146:7777`, and unrecoverable negative control), requiring
  `git clone` + `git fsck --strict` + exact `HEAD` on every positive leg.
- `test/scripts/test_fractal_binary_mm.sh` (`make mm-fractal-bin`): fetches
  the signed + notarized macOS x86_64 `c-ipfs` release on BPro (arm64),
  packetizes it (9,550,672 bytes → 6,142 slices), drops 683 leaves + flips
  1 parity, stages/serves them from M1 (arm64, `git@DeepSpaceM1.local`), repairs
  and runs the x86_64 binary under Rosetta 2 on M1, then has an Intel Mac
  (x86_64, `git@DeepSpaceX86.local`) compile `fractal_remote.c` natively, fetch
  all 684 mangled slices over M1's IPFS HTTP gateway, repair, verify exact
  SHA-256 + `codesign --verify`, and execute `c-ipfs version` natively on
  Intel x86_64.
- `test/scripts/test_fractal_car_nostr.sh` (`make mm-fractal-car`): exports
  the deployed `docs/wasm/` DAG as a CAR (5 blocks, 156,961 bytes), sends
  kind 39078 (manifest) + kind 39079 (16 KiB base64 slices, under the
  60,000-byte `NOSTR_STORE_MAX_EVENT`) through `ws://209.38.92.146:7777`,
  and on M1 fetches ONLY from Nostr, Schnorr-verifies every event, omits 1
  leaf to force XOR repair, checks exact CAR SHA-256, `dag import`s into a
  fresh repo, and verifies `cat <root>/index.html`.
- `test/scripts/test_ipfswatch_fractal.sh` (`make test-watch-fractal`):
  `ipfswatch --once` adds a packetized 200,003-byte payload (128 files) to
  an isolated daemon; local slices are wiped, all 127 slices + manifest are
  recovered via IPFS `/api/v0/cat`, one slice is corrupted and another
  dropped, and reconstruction still matches the original bytes.
- `test/scripts/bench_fractal_vs_ipfs.sh` (`make mm-bench-fractal`): WAN
  benchmark (BPro ↔ `syd1`) on a deterministic 32 MiB nested folder
  comparing IPFS `add -r` + gateway fetch against Fractal packetize +
  minimal repairing-set fetch (1/3 leaves withheld; `(sibling + parity)` for
  damaged pairs, `(left + right)` for intact pairs, stored via
  `/api/v0/block/put` — equal 32 MiB WAN bytes, since XOR parity buys
  availability rather than compression) + 0-RTT local XOR repair, plus an
  absent-CID wait comparison.
- `test/scripts/test_wasm_codec.sh`: WASM packetize, slice SHA-256 vs
  Node/multiformats, CIDv1 `raw` digest equality, mangled WASM repair, and
  malformed-manifest rejection.
