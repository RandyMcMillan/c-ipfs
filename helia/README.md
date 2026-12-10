# helia/ — JS libp2p interop test harness

A vendored copy of [`RandyMcMillan/helia-ipfs-relay`](https://github.com/RandyMcMillan/helia-ipfs-relay):
a headless **JavaScript libp2p / Helia node** used to test c-ipfs against a
*third* independent implementation (alongside c-ipfs/C and kubo/Go). It is a
full libp2p stack — noise, yamux, identify, ping, kad-dht, gossipsub, autonat,
**circuit-relay-v2 (server)**, and **dcutr** — so it exercises c-ipfs's relay
client, DCUtR, and basic connection/identify against JS.

## Run the headless node

From the repo root (installs deps, disables public bootstrap):

```bash
make helia-serve
```

The browser page (`index.html`) loads `relay.js` — a committed esbuild
bundle of `app.js` (the browser cannot resolve `app.js`'s bare npm imports
directly). Regenerate it after changing `app.js` or its dependencies:

```bash
cd helia && npm run build
```

To re-enable public bootstrap for that run:

```bash
make helia-serve BOOTSTRAP=1
```

Or directly:

```bash
cd helia
npm install
NO_BOOTSTRAP=1 node server.js
```

It prints its peer id and listen addrs. Defaults were moved off 4001/4002 (IPFS
Desktop uses those) to **4501 (TCP)** and **4502 (WS)**; override with
`LIBP2P_TCP_PORT` / `LIBP2P_WS_PORT`. It also serves an HTTP page + `/api/relay`
on `PORT` (default 8080).

## Test c-ipfs against it

The automated path (what CI runs) is one command from the repo root:

```bash
make test-helia
```

It starts this node isolated (NO_BOOTSTRAP=1, ports 4611-4613), runs the
v2-stack dial probe, verifies the autorelay RESERVE, and measures connection
persistence. Manual equivalents:

Basic C↔JS interop (noise/yamux/identify):

```bash
IPFS_PATH=/tmp/c ./ipfs daemon &            # a c-ipfs daemon
IPFS_PATH=/tmp/c ./ipfs swarm connect /ip4/127.0.0.1/tcp/4501/p2p/<HELIA_PEER_ID>
```

c-ipfs as a relay client against the Helia relay server — set in the c-ipfs
config, then start the daemon and watch for `autorelay: RESERVED`:

```json
"Swarm": { "RelayClient": { "Enabled": true,
  "StaticRelays": ["/ip4/127.0.0.1/tcp/4501/p2p/<HELIA_PEER_ID>"] } }
```

## Pinned versions (tracked for ongoing compat)

All dependencies are exact-pinned in `package.json` (+ committed
`package-lock.json`); CI installs with `npm ci`. When bumping a package,
re-run `make test-helia` — each row maps to a c-ipfs code path that must keep
interoperating with it.

| package | pinned | exercises in c-ipfs |
|---|---|---|
| `libp2p` | 3.5.1 | overall JS libp2p stack behavior |
| `@libp2p/noise` | 17.0.7 | `/noise` XX handshake (`c-libp2p/v2/src/conn/noise.c`) |
| `@libp2p/yamux` | 8.0.7 | `/yamux/1.0.0` — **sends no SYN-ACK** (see shim #1 in `docs/INTEROP.md`) |
| `@libp2p/identify` | 4.1.18 | `/ipfs/id/1.0.0` + push, observedAddr |
| `@libp2p/ping` | 3.1.17 | `/ipfs/ping/1.0.0` |
| `@libp2p/circuit-relay-v2` | 4.2.17 | hop/stop server vs our relay client + `/p2p-circuit` listener |
| `@libp2p/dcutr` | 3.0.32 | `/libp2p/dcutr` hole punching |
| `@libp2p/autonat` | 3.0.32 | AutoNAT v1 dial-back |
| `@libp2p/kad-dht` | 16.4.9 | `/ipfs/kad/1.0.0` |
| `@libp2p/gossipsub` | 15.0.23 | `/meshsub/1.1.0` strict signatures + hub forwarding + GRAFT/IHAVE-IWANT (`test_kubo_pubsub.sh`, `test_gossipsub_signature_verify`) |
| `@libp2p/tcp` | 11.0.32 | TCP transport |
| `@libp2p/websockets` | 10.1.25 | WS transport (browser page path) |
| `@libp2p/bootstrap` | 12.0.36 | public bootstrap (disabled under `NO_BOOTSTRAP=1`) |
| `nostr-tools` | 2.26.1 | NIP-01 event sign/verify vs c-libnostr (`nostr-interop.js`, `test/scripts/test_nostr_interop.sh`) |
| `helia` / `@helia/unixfs` | 7.1.16 / 8.0.9 | content layer (browser page + `wasm-codec-test.mjs` CAR/UnixFS oracle) |
| `multiformats` | 14.0.8 | CID/varint/sha2 oracle for `wasm-codec-test.mjs` |
| `@ipld/dag-cbor` | 10.0.2 | canonical DAG-CBOR encode/decode oracle for `wasm-codec-test.mjs` |
| `@ipld/car` | 6.2.1 | CAR v1 writer/reader oracle for `wasm-codec-test.mjs` + `test_wasm_pages.mjs` |
| `puppeteer-core` | 22.15.0 | drives system Chrome/Chromium for `test_wasm_pages.sh` (GitHub Pages WASM playground interop) |

Node >= 22 required (`engines`).

## Nostr interop (nostr-tools)

`nostr-interop.js` is a NIP-01 sign/verify CLI used by
`test/scripts/test_nostr_interop.sh` to round-trip events between JS
(nostr-tools) and C (c-libnostr via `test/test_nostr_interop_probe`): C signs
→ JS verifies, JS signs → C verifies, both must derive identical event ids,
and both must reject tampered content. No network or daemons needed:

```bash
./test/scripts/test_nostr_interop.sh
```

## Status / known issue

- Basic connect + identify between c-ipfs and this node is verified.
- The relay reservation **completes** (`autorelay: RESERVED`, `/api/relay`
  shows `reservations: 1`) — this needed the yamux SYN-ACK deadline shim
  (JS-yamux never ACKs a new stream; see `docs/INTEROP.md` shim #1).
- The ~13 s post-reserve connection drop is **fixed** (js-yamux FINs streams
  on WINDOW_UPDATE frames, which c-libp2p's v2 reader dropped — root cause in
  `docs/INTEROP.md`). The connection now survives the 10 s interval pings;
  `test/scripts/test_helia_interop.sh` Test 3 hard-gates 25 s of persistence.
- `app.js` / `index.html` are the in-browser Helia node (the gh-pages app); it
  can only reach c-ipfs over WebSocket, which c-ipfs has (`ws_listen`) but has
  not yet wired into the daemon.

`node_modules/` and `repo.bundle` are gitignored — run `npm install` after checkout.
