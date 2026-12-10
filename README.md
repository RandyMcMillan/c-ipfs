# C-IPFS
IPFS implementation in C (not just an API client library) — daemon, CLI, TUI,
and a nostr+git hybrid protocol, tracking Kubo v0.43 interoperability.

## Quick start

```bash
git submodule update --init --recursive
make all
./main/ipfs init
./main/ipfs daemon
```

Then, from another shell:

```bash
./main/ipfs add MyFile.txt      # prints a CID
./main/ipfs cat <cid>           # retrieve it
./main/ipfs get <cid> -o out/   # recursive export (directories supported)
./main/ipfs tui                 # live node dashboard
```

`make install PREFIX=$HOME/.local` installs `c-ipfs` (and libraries) so it can
be put on PATH; `BIN_NAME=ipfs` if you want the plain name.

## Highlights

- **Official IPFS WebUI works against c-ipfs** — connect, Status (shows
  `AGENT c-ipfs`), Peers map/table, Settings. One command runs the whole
  loop (fetches the official webui release CAR, extracts it with c-ipfs
  itself, serves it same-origin, and runs the API contract gate):

  ```bash
  make webui-test            # OPEN=1 opens a browser
  ```

- **Kubo-compatible HTTP API** (`/api/v0`): version, id, add/cat/ls/get,
  refs, block, dag (CAR import/export), pin, repo/stat, stats/{bw,repo,dht},
  swarm/{peers,connect}, name (IPNS), dns, dht, config, commands, and more.
  The webui contract is regression-gated against BOTH c-ipfs and kubo in CI
  (binary-swap differential).

- **libp2p v2 stack in C** (c-libp2p submodule): noise, yamux, multistream,
  identify (+ observedAddr), TCP + WebSocket transports, circuit relay v2
  (client + hop/serve), DCUtR hole punching (verified kubo↔c-ipfs over real
  NATs in CI), autorelay, mDNS, gossipsub mini-hub.

- **Terminal dashboard (Rust + ratatui)**: `cipfs-tui <repo> [--online]`
  (`--features tui` in `rust/`) — Node, Swarm, Pubsub, and Logs tabs with
  log severity/source filters, follow mode, `?` keybind help, and `q` /
  `Ctrl+C` quit. `--demo` runs a deterministic offline fixture;
  `--screenshot <dir>` exports all tabs headlessly. The legacy C
  `c-ipfs tui` (tuibox) is frozen and disabled in the CLI. See
  [`rust/README.md`](rust/README.md) and
  [`docs/screenshots/`](docs/screenshots/).

- **ipfswatch**: `c-ipfswatch <path>...` — kubo-semantics filesystem
  watcher: adds changed files through the daemon's HTTP API and prints
  kubo-shaped `{"Name","Hash","Size"}` lines. `--api`, `--interval`,
  `--once`. Installed as `$(BIN_NAME)watch` (ipfswatch with
  `BIN_NAME=ipfs`).

- **Folder sync**: `c-ipfs sync <dir>` keeps a directory's
  IPNS name pointing at its freshest tree — add on change, pin, republish.
  Multiple watches per repo supported (one per directory).

- **Mesh tooling**: `scripts/log-gossip.sh` pipes log lines to a gossipsub
  topic and reads them back (works against c-ipfs and kubo — observe
  remote machines over the mesh); `scripts/latency-bench.sh` measures
  connect / swarm-ping / pubsub round-trip / add-cat latency against any
  peer (LAN or DigitalOcean).

- **Blossom server** (BUD-01/04/05/06) on the gateway port: nostr-authed
  blob upload/serve where small blobs' CIDv1 IS their sha256 — Blossom
  blobs are ordinary IPFS content, with bitswap fetch-through + pin on
  cache miss.

- **NIP-01 nostr relay** built in, plus `/nostr/1.0.0` (nostr events as a
  libp2p stream) bridged to a gossipsub topic, all on one verified event
  store. Includes NIP-11 metadata, NIP-50 `search`, negentropy set
  reconciliation (`ipfs nostr negsync`, differential-tested against
  strfry), CAR snapshot export/import (`ipfs nostr store-export` /
  `store-import`), and a relay crawler (57 embedded seeds + repo
  `nostr/relays.yaml` + online lists + prior catalog; `--offline` to skip
  online) feeding `ipfs nostr asmap` (Bitcoin Core binary `asmap.raw`
  codec + Team Cymru ASN / `asmap.json` export). Multi-region droplet
  fleets: `scripts/do-fleet.sh`.

- **Rust workspace** (`rust/`): safe `cipfs` crate + `cipfs-sys` FFI over
  `libipfs.a`, shipping `cipfs`, `cipfswatch`, `cgnostr`, and git remote
  helpers (`cargo binstall cipfs`), plus the `cipfs-tui` dashboard and the
  `TUI Screenshots` workflow. See [`rust/README.md`](rust/README.md).

- **Design & protocol notes**: BFT time consensus and Unix-epoch clock
  invariants in [`docs/BFT_TIME.md`](docs/BFT_TIME.md); Kubo conformance
  status and audit ledger in [`PROTOCOL_GAPS.md`](PROTOCOL_GAPS.md);
  embedding `libipfs.a` in [`docs/EMBEDDING.md`](docs/EMBEDDING.md);
  Apple/cosign verification in [`docs/SIGNING.md`](docs/SIGNING.md).

## Testing

```bash
make test-all              # every maintained suite, auto-skipping missing deps
make test-all NETWORK=1    # + public-network suites
make nat-test ROLE=relay   # two-machine NAT/relay/DCUtR test (see scripts/nat-test.sh)
```

`make test-all` runs the C battery (210 tests) plus the sync/tui/nostr/
blossom/webui/ipfswatch gates, the pubsub surface + mesh gates
(pubsub-http and pubsub-mesh, both with kubo as the differential control),
kubo-interop suites (noise, swarm, relay, IPNS-pubsub,
webui contract as the kubo control, NAT triangle), and helia (JS libp2p)
interop — each suite skips cleanly when its dependency (kubo, node,
helia deps, lsquic build) is absent. CI runs the same gates on every push,
plus nightly real-NAT DCUtR over cloud droplets.

## Nostr Hybrid Protocol

This fork adds a **nostr + ipfs + git** hybrid protocol for decentralized
discovery, storage, and versioning.

### CLI

```bash
# Announce IPFS content over nostr (kind 1064)
ipfs nostr publish --cid Qm... --content "hello world"

# Announce a git repo backed by IPFS (kind 30617)
ipfs nostr repo --id myrepo --name "My Repo" --cid QmRepoCID

# Publish repo state with RBSR fingerprint (kind 30618)
ipfs nostr state --repo <pubkey>:myrepo --refs refs.txt

# Publish relay recommendations (kind 10317)
ipfs nostr grasp --relay wss://relay.damus.io

# Publish patches and issues (kind 1617 / 1621)
ipfs nostr patch --repo <pubkey>:myrepo --subject "fix" --body "..."
ipfs nostr issue --repo <pubkey>:myrepo --subject "bug" --body "..."

# Verify a nostr event signature
ipfs nostr verify --event '{"id":"...","pubkey":"...","sig":"..."}'

# Reuse an existing secret key
ipfs nostr publish --cid Qm... --seckey 0000...0001
```

### Self-Hosting

```bash
./scripts/selfhost.sh
```

Archives tracked source files, adds the tarball to IPFS, and emits a signed
nostr event announcing the CID.

### RBSR — Range-Based Set Reconciliation

Repo state events carry an RBSR fingerprint instead of raw refs. Two peers
can efficiently agree on which refs differ using binary bisection of range
fingerprints (count + XOR checksum). See `rbsr/` and `nostr/README.md`.

## For techies (ipfs spec docs):
* [getting started](https://github.com/ipfs/specs/blob/master/overviews/implement-ipfs.md)
* [specifications](https://github.com/ipfs/specs)
* [getting started](https://github.com/ipfs/community/issues/177)
* [libp2p](https://github.com/libp2p/specs)

## Kubo compatibility target

[`ipfs-compatibility-profile.json`](ipfs-compatibility-profile.json) is the
versioned interoperability target for this implementation. The corresponding
[`ipfs-compatibility-matrix.json`](ipfs-compatibility-matrix.json) records the
current source-backed audit, gaps, and evidence. A feature is conformant only
after its matrix entry has interoperability test evidence.
[`PROTOCOL_GAPS.md`](PROTOCOL_GAPS.md) is the living, numbered ledger of what
works, what's partial, and what's next.

## Prerequisites: To compile the C version you will need, all included as submodules:
* [lmdb](https://github.com/jmjatlanta/lmdb)
* [c-protobuf](https://github.com/Agorise/c-protobuf)
* [c-multihash](https://github.com/Agorise/c-multihash)
* [c-multiaddr](https://github.com/Agorise/c-multiaddr)
* [c-libp2p](https://github.com/Agorise/c-libp2p)

And of course this project at https://github.com/RandyMcMillan/c-ipfs

## How to compile the C version:
```
git submodule update --init --recursive
make all
```

## CI

GitHub Actions builds on Ubuntu and macOS with smoke tests (init, add/cat,
selfhost) and the full battery, plus dedicated workflows: kubo-interop
(including the webui binary-swap differential), helia-interop (JS libp2p +
nostr-tools), and a nightly real-NAT DCUtR run against cloud droplets.
