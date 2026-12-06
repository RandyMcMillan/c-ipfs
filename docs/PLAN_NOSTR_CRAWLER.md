# PLAN_NOSTR_CRAWLER — a C nostr crawler with the IPFS hybrid edge

Reference: `../gnostr/crawler/` (Rust). What it is: a relay crawler —
maintains a relay set (`relays.yml`, plus a `shitlist.yaml`), fetches
NIP-11 relay metadata, opens per-relay REQ streams, ingests events,
scores relays (latency/uptime/counts), tracks pubkeys, and surfaces it
all through an API, a TUI, and a generated relays HTML page.

We build the same thing in C on pieces that already exist, plus the one
thing the Rust crawler cannot do: anchor crawl output in IPFS.

## Existing pieces (do not rebuild)

- `nostr/nostr_client.c`: wss dial + `ipfs_nostr_relay_publish` +
  `ipfs_nostr_relay_query_single` (one-shot REQ). TLS works since the
  lws-with-SSL rebuild.
- `nostr/store.c` + lmdb: local event store (the NIP-01 relay gate #38
  already ingests/dedups/serves events over websocket from a daemon).
- c-libnostr: NIP-11 relay-information-document struct + serialization
  (library-ready, not yet wired into our serving path).
- `nostr/nip01.c`, `tag.c`, `kind.c`: filter/event plumbing.
- Release/ops identity + relay caveats: AGENTS.md §Agent communications
  (offchain.pub leads; damus/nos.lol/primal shadow-drop fresh keys).

## Phases

1. **Relay-set + NIP-11 harvest** (`nostr/crawl.c`, `ipfs nostr crawl
   --relays relays.yml`): parse the same YAML shape as gnostr's
   relays.yml (small hand parser — the file is a flat list), HTTP GET
   each relay with `Accept: application/nostr+json`, parse NIP-11 into
   `struct NostrRelayMeta` (c-libnostr's document), persist to lmdb
   under a `crawl/` keyspace with fetch timestamps. Concurrency: the
   util thread pool, N=8 dials. Gate: crawl the default set, assert
   ≥1 metadata doc parsed + stored, print a table.
2. **Event ingest**: per-relay persistent REQ (extend nostr_client with
   a streaming subscription — the query path already frames
   EVENT/EOSE; keep the socket open past EOSE), events into
   `nostr/store.c` with per-relay provenance. Rate-limit + shitlist
   (`shitlist.yaml` compat: skip listed relays). Gate: two relays, N
   events ingested, dedup across relays verified by event id.
3. **Scoring + relay directory**: latency (dial+EOSE time), uptime
   (probe history), event counts; render a relays table
   (`ipfs nostr crawl --report`), and — the hybrid edge — export the
   directory as a CAR + publish under an IPNS name so the crawl result
   is itself content-addressed and fetchable by any IPFS node
   (`ipfs dag export`/`name publish` machinery already exists).
   Optionally announce each refresh as a kind-1064 publish via the
   existing `ipfs nostr publish`.
4. **Surface**: `/api/v0/nostr/crawl*` endpoints (status, relay table),
   a TUI tab (tui work is queued separately), and the static HTML
   render (mirrors relays_html.rs) into the gh-pages overlay.

## c-ipfswatch nostr broadcast (companion producer)

Yes — worth having, small: `ipfswatch --nostr-relay <wss://...>`
(+ `NOSTR_SECKEY` env or `--nostr-key <hex>`). On each successful
add/IPNS refresh, emit the EXISTING kind-1064 IPFS-content event
(`ipfs_nostr_event_make_ipfs_content`, same as `ipfs nostr publish`)
with the new root CID + a `path` tag; on `commit` snapshots, include
the commit CID. In-process calls into `nostr/` (no CLI shell-out).
That turns a watched folder into a live, followable content feed —
`nak req -k 1064 -a <node pubkey>` IS the folder's changelog. Default
off; no key configured → no-op. Lands naturally beside phase 1 (it is
the same producer plumbing) and gives the crawler something of ours to
crawl.

## Hybrid identity note (the "identify as any/all" story)

One daemon, three protocol faces, each on its own port/wire — all
present today except the last inch of NIP-11:

- libp2p identify: an IPFS node (identify/push, observedAddr — #14).
- bitcoin P2P: a bitcoin node — full version handshake with
  configurable user agent (`bitcoin/btc_cadence.c`,
  `IPFS_BTC_USERAGENT`).
- nostr: NIP-01 relay over websocket (`Nostr.Relay` config; gate #38
  proves EVENT/OK/REQ/EOSE). Missing inch: answer the NIP-11
  `Accept: application/nostr+json` HTTP probe on that same port using
  c-libnostr's document builder, so relay-list crawlers (including
  ours) see a first-class relay. Track under phase 1.
