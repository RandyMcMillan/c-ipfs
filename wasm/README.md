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
- `dagPbLinks`, `unixfsInspect`, `unixfsFileBytes` (accept DAG-PB nodes or
  bare `UnixFS.Data`, strictly decoded)
- `openStore()` — in-memory block store with `put`, `importCar` (CAR v1
  reader with sha2-256 block verification), `cat` (UnixFS/DAG-PB chunked
  reassembly, digest-keyed across CIDv0 links and CIDv1 raw leaves), and `ls`
- `asmapNew()` / `asmapDecodeRaw()` — 128-bit prefix trie + Bitcoin Core
  `asmap.raw` bit-packed codec
- `fractalPacketize(data, leafSize?)` / `fractalFromJson(json)` — Fractal
  XOR-parity tree (`docs/FRACTAL_PROTOCOL.md`): `manifest()`, `getSlice(id)`,
  `setSlice(id, bytes)`, `repair()`, `free()`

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

### Run the playground locally

Build (via `emcc` or Docker), sync `docs/wasm/`, and serve the browser
playground (CIDv1 encoder, CAR inspector, ASMap, Fractal XOR-parity repair)
at `http://127.0.0.1:8088/`, opening your default browser:

```bash
make wasm-serve
```

Custom port without opening a browser:

```bash
make wasm-serve WASM_PORT=9000 WASM_OPEN=0
```

Force a fresh WASM rebuild before serving:

```bash
make wasm-serve REBUILD=1
```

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
the three Bitcoin Core `asmap.py` golden vectors from
`test/nostr/test_asmap.h`, and Fractal XOR-parity packetize / mangled-slice
repair across empty, odd-split, and multi-level trees.

```bash
./test/scripts/test_wasm_codec.sh
```

### GitHub Pages browser interop gate

`test/scripts/test_wasm_pages.sh` drives headless Chrome/Chromium via
`puppeteer-core` (no browser download; `CHROME_BIN` overrides autodetect)
against the `docs/wasm/index.html` playground: WASM instantiation,
DAG-JSON → canonical DAG-CBOR → CIDv1, ASMap lookup + `asmap.raw` golden
vector, and a real CAR v1 `File` drop + `cat`, asserting zero console/page
errors.

```bash
./test/scripts/test_wasm_pages.sh
```

The deployed GitHub Pages site (`RandyMcMillan/ipfs-gh-pages`) publishes a
repo viewer SPA plus `repo-manifest.json` and `repo.car` — raw `docs/...`
paths are not served as static files by GitHub Pages. To run the playground
from the deployed site, serve its root CID through an IPFS gateway
(`/ipfs/<root>/docs/wasm/`).

`test/scripts/test_wasm_pages_car.sh` exercises that full pipeline: it reads
the live `repo-manifest.json` + `repo.car`, extracts the `docs/wasm/` DAG,
imports it into an isolated c-ipfs repo (`c-ipfs dag import`), serves it over
the c-ipfs HTTP gateway, and runs the headless-Chrome gate against
`http://127.0.0.1:<port>/ipfs/<root>/docs/wasm/`:

```bash
./test/scripts/test_wasm_pages_car.sh
```

You can also point `test_wasm_pages.sh` at any gateway URL directly, or
resolve the manifest automatically with `--from-pages-manifest` +
`--gateway`:

```bash
./test/scripts/test_wasm_pages.sh --from-pages-manifest https://randymcmillan.github.io/c-ipfs/repo-manifest.json --gateway http://209.38.92.146:8080
```

CI: `.github/workflows/wasm-codec.yml` (`workflow_dispatch` with optional
`emsdk_version`, `commit`, `pages_car`, and `url`, plus PR/push path
filters). Set `commit=true` on dispatch to publish the browser bundle +
`docs/wasm/index.html` to `docs/wasm/`.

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
