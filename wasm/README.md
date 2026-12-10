# c-ipfs WebAssembly codec kit

Plan: `docs/PLAN_LONGTAIL.md` §7 and `docs/PLAN_BINDINGS.md` §2 (three phases:
codec kit → WASI node → browser node).

## Phase A — codec kit (shipped)

`exports.c` compiles the verified c-ipfs C codecs to `wasm32` with Emscripten
(`emscripten/emsdk:4.0.10`). No sockets, threads, OpenSSL, or LMDB — the
`.wasm` binary is ~95 KiB.

Exported surface (`cipfs-codec.mjs` + `cipfs-codec.d.ts`):

- `version()`, `sha256`, `multihashSha256`, `multihashUnwrap`
- `varintEncode` / `varintDecode`
- `multibaseEncode` / `multibaseDecode` (`z` base58btc, `b` base32, `f` base16)
- `cidParse` (`Qm…`, `bafy…`, `/ipfs/<cid>`), `cidBuild`, `cidFromBytes`
- `dagJsonToCbor` / `cborToDagJson` / `cborDecode` (canonical RFC 7049 §3.9
  map ordering, tag-42 `{"/": "<cid>"}` links, `{"/": {"$bytes": "<b64>"}}`
  byte strings — shared with `ipfs dag put/get` via `ipld/dag_json.c`)
- `dagPbLinks`, `unixfsInspect`, `unixfsFileBytes`
- `openStore()` — in-memory block store with `put`, `importCar` (CAR v1
  reader with sha2-256 block verification), `cat` (UnixFS/DAG-PB chunked
  reassembly, digest-keyed across CIDv0 links and CIDv1 raw leaves), and `ls`
- `asmapNew()` / `asmapDecodeRaw()` — 128-bit prefix trie + Bitcoin Core
  `asmap.raw` bit-packed codec

### Build

With a local Emscripten SDK:

```bash
make -C wasm all
```

Or with Docker (no local `emcc` required):

```bash
make -C wasm docker
```

Outputs land in `wasm/build/` (`cipfs-codec.wasm`, `cipfs-codec-glue.mjs`).

### Usage (Node.js ≥ 22 or browser ES module)

```javascript
import { createCipfsCodec } from './wasm/cipfs-codec.mjs';

const codec = await createCipfsCodec();
const cbor = codec.dagJsonToCbor('{"zeta":[1,2,3],"alpha":"cbor-check"}');
const cid = codec.cidBuild(1, 0x71, codec.sha256(cbor));
console.log(cid.toString);
// bafyreihlygrpzugfdllxqjqmih2lcf7eqrgmzbedsmy56i5dpngfq7ll5e

const store = codec.openStore();
const { roots, blocks } = store.importCar(carBytes);
const fileBytes = store.cat(roots[0]);
```

### Helia differential gate

`helia/wasm-codec-test.mjs` cross-checks the WASM outputs against
`multiformats` (varint, CID, sha2), `@ipld/dag-cbor`, `@ipld/car`, and
`@helia/unixfs` (including a 1.5 MiB chunked file + nested directory CAR),
plus the three Bitcoin Core `asmap.py` golden vectors from
`test/nostr/test_asmap.h`.

```bash
./test/scripts/test_wasm_codec.sh
```

CI: `.github/workflows/wasm-codec.yml` (`workflow_dispatch` with optional
`emsdk_version`, plus PR/push path filters). Set `commit=true` on dispatch to
publish the browser bundle + `docs/wasm/index.html` to `docs/wasm/`.

### Release artifact

Tags build `cipfs-codec_<ver>_wasm.tar.gz` (with `.sha256` and cosign
keyless `.sig`/`.pem`) in `.github/workflows/release.yml`, gated on the
Helia differential suite. The raw `cipfs-codec.wasm`, `cipfs-codec-glue.mjs`,
`cipfs-codec.mjs`, and `cipfs-codec.d.ts` are also attached to each release.

## Phase B — node under WASI (planned)

Gate: `test/scripts/test_wasm_kubo.sh` — the WASI build (wasmtime,
`wasi:sockets`) runs `swarm connect` + `cat` against a local kubo. Status:
not started.

## Phase C — browser full node (decision point)

wss-only transport, single-threaded event loop. Revisit after Phase B.
Status: not started.
