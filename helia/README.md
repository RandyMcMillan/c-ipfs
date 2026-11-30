# helia/ — JS libp2p interop test harness

A vendored copy of [`RandyMcMillan/helia-ipfs-relay`](https://github.com/RandyMcMillan/helia-ipfs-relay):
a headless **JavaScript libp2p / Helia node** used to test c-ipfs against a
*third* independent implementation (alongside c-ipfs/C and kubo/Go). It is a
full libp2p stack — noise, yamux, identify, ping, kad-dht, gossipsub, autonat,
**circuit-relay-v2 (server)**, and **dcutr** — so it exercises c-ipfs's relay
client, DCUtR, and basic connection/identify against JS.

## Run the headless node

```bash
cd helia
npm install
node server.js
```

It prints its peer id and listen addrs. Defaults were moved off 4001/4002 (IPFS
Desktop uses those) to **4501 (TCP)** and **4502 (WS)**; override with
`LIBP2P_TCP_PORT` / `LIBP2P_WS_PORT`. It also serves an HTTP page + `/api/relay`
on `PORT` (default 8080).

## Test c-ipfs against it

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

## Status / known issue

- Basic connect + identify between c-ipfs and this node is verified.
- The relay reservation does not complete yet: this node closes the connection
  ~13s after connect (connection-manager prune / idle timeout on a busy public
  node), which drops the in-progress reserve. Investigating c-ipfs keepalive vs
  the peer's connection manager is the next step.
- `app.js` / `index.html` are the in-browser Helia node (the gh-pages app); it
  can only reach c-ipfs over WebSocket, which c-ipfs has (`ws_listen`) but has
  not yet wired into the daemon.

`node_modules/` and `repo.bundle` are gitignored — run `npm install` after checkout.
