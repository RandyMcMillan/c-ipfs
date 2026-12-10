# PLAN_NOSTR_CRAWLER — a C nostr crawler with the IPFS hybrid edge

Reference: `../gnostr/crawler/` (Rust) — reviewed 2026-12-07. Module map worth
adopting: `relay_manager/sources.rs` (bootstrap seed sources + shitlist
denylist), `processor.rs` (buckets relays by NIP — the discovery engine),
`relay_fetch.rs` (concurrent NIP-11 metadata fetch over HTTP(S)),
`relays.rs`/`relay_io.rs` (file catalog + liveness checks), `query/` (generic
REQ builder), `api.rs`/`stats.rs` (HTTP surface). What it is: a relay
crawler — maintains a relay set (`relays.yml` + `shitlist.yaml`), fetches
NIP-11 relay metadata, opens per-relay REQ streams, ingests events, scores
relays (latency/uptime/counts), tracks pubkeys, and surfaces it all through
an API, a TUI, and a generated relays HTML page.

We build the same thing in C on pieces that already exist, plus the one
thing the Rust crawler cannot do: anchor crawl output in IPFS.

## Existing pieces (do not rebuild)

- `nostr/nostr_client.c`: wss dial + `ipfs_nostr_relay_publish` +
  `ipfs_nostr_relay_query` (STREAMING REQ — one event-JSON per line until
  EOSE, added with the `ipfs nostr req` verb; supersedes the one-shot
  `query_single` this plan originally assumed). TLS works since the
  lws-with-SSL rebuild.
- `nostr/store.c` + lmdb: local event store (the NIP-01 relay gate #38
  already ingests/dedups/serves events over websocket from a daemon).
- c-libnostr: NIP-11 relay-information-document struct & serialization
  (library-ready, not yet wired into our serving path).
- `nostr/nip01.c`, `tag.c`, `kind.c`: filter/event plumbing — r-tag
  extraction for relay discovery lands here.
- Release/ops identity + relay caveats: AGENTS.md §Agent communications
  (offchain.pub leads; damus/nos.lol/primal shadow-drop fresh keys →
  those names seed our shitlist, not just the crawl graph).
- jsmn (vendored, `repo/fsrepo/jsmn.h`): JSON parsing for NIP-11 docs —
  no new dependency.

## Phases

1. **Relay-set + NIP-11 harvest** (`nostr/crawl.c`, `ipfs nostr crawl
   --relays relays.yml`): parse the same YAML shape as gnostr's
   relays.yml (small hand parser — the file is a flat list), HTTP GET
   each relay with `Accept: application/nostr+json` (curl — already
   linked), parse NIP-11 into `struct NostrRelayMeta` (c-libnostr's
   document) via jsmn, persist to lmdb under a `crawl/` keyspace with
   fetch timestamps. Concurrency: the util thread pool, N=8 dials.
   Shitlist filtering (gnostr's `shitlist.yaml` shape) applies at
   ingest. Gate: crawl the default set, assert ≥1 metadata doc parsed +
   stored, print a table.
   **STATUS 2026-12-10 (bootstrap parity with gnostr/crawler):** without
   `--relays`, the target set merges four sources (`crawl_load_bootstrap`):
   (1) the 57 embedded seeds aligned with `gnostr/crawler/src/relays.yaml`
   (+ our `syd1` relay), (2) optional `<repo>/nostr/relays.yaml`,
   (3) the two online HTTPS lists (`permissionlesstech/bitchat`
   `online_relays_gps.csv` and `sesseor/nostr-relays-list` `relays.txt`;
   skip with `--offline`, force with `--online`), and (4) all previously
   cataloged LMDB relays. Lines are normalized with gnostr's
   `relay_io` rules (`crawl_parse_relay_line`: `- ` YAML markers, CSV
   first-column truncation, bare-host `wss://` upgrade, trailing-slash
   dedupe, private/CGNAT IPv4 rejection) plus strict authority checks
   (`crawl_valid_relay_host`): ASCII LDH / punycode `xn--` labels only
   (raw UTF-8 and upstream mojibake such as `relaÃ§Ã£o.0xchat.com` are
   rejected instead of wasting a DNS probe), numeric port `1..65535`,
   printable-ASCII paths. `--discover` caps concurrent
   websocket REQ streams at `--max-active-relays` (default 50, matching
   gnostr) while NIP-11 probing every uncataloged relay in the full set.
2. **Discovery: NIP-65 + r-tag relay harvest + event ingest**: per-relay
   streaming REQ (the `ipfs_nostr_relay_query` path already frames
   EVENT/EOSE) for recent kind-10002 (NIP-65 relay-list metadata — the
   gold source: each event IS a relay list) plus kind-0/1/3/6 for
   ambient `r` tags; harvest relay URLs into the candidate set; new
   candidates get a liveness check (dial) + NIP-11 probe (phase-1 code)
   before joining the set. Events into `nostr/store.c` with per-relay
   provenance. Rate-limit + shitlist. Gate: two relays, N events
   ingested, dedup across relays verified by event id, ≥1 NEW relay
   discovered from r-tags and probed.
   **STATUS 2026-12-07 (discovery + ingest landed):** `ipfs nostr crawl
   --discover [--limit N] [--no-ingest]` does the r-tag harvest (kinds
   10002/3/1/6/30166/10166 via `ipfs_nostr_relay_query`, thread pool),
   candidate NIP-11 probe, catalog store with `discovered_from` provenance
   and a DISCOVERED-FROM report column. Harvested events are ingested into
   `nostr/store.c` (`ipfs_nostr_store_put` — verifies + dedups by event id
   internally, the relay gate's own store), with first-seen per-relay
   provenance under the LMDB `crawl/provenance/<event-id>` keyspace.
   Still open for this phase: rate-limit beyond `--limit`, cross-relay
   dedup is store-internal (no crawl-side seen-set needed so far).
3. **Scoring + relay directory**: latency (dial+EOSE time), uptime
   (probe history), event counts; render a relays table
   (`ipfs nostr crawl --report`), and — the hybrid edge — export the
   directory as a CAR + publish under an IPNS name so the crawl result
   is itself content-addressed and fetchable by any IPFS node
   (`ipfs dag export`/`name publish` machinery already exists).
   Optionally announce each refresh as a kind-1064 publish via the
   existing `ipfs nostr publish`. Downstream consumer: the relay
   directory feeds self-healing relay-set selection (release announces
   and comms prefer alive, NIP-11-verified relays from OUR catalog
   instead of the hardcoded default set).
   **STATUS 2026-12-08 (scoring + export landed):** records carry
   `probes_ok`/`probes_fail`/`latency_ms` (CURLINFO_TOTAL_TIME of the
   NIP-11 fetch)/`events_seen` (per-relay harvest volume, folded in
   after the discover REQ loop); failed probes upsert minimal records
   keeping the last good document, so uptime history survives bad runs.
   Probe failures are classified (`crawl_classify_probe`) into `last_error`
   (`auth` 401/402/403/407, `gone` 404/410/451, `rate-limit` 429, `server`
   5xx, `http`, `dns`, `tls`, `timeout`, `network`, `bad-doc`), persisted in
   LMDB + `relays.json`, and surfaced in the `PROBE` column. Per-relay
   failure lines sit behind `DEBUG_crawl=true`; normal runs print one
   `crawl: probes: N ok, M failed (...)` summary. `gone`/`dns` relays are
   excluded from `relays.yaml` and the published kind-10002 seed list.
   `--report` prints UP%/LAT/EVTS/PROBE columns. `ipfs nostr crawl
   --export [--publish]` renders relays.json + index.html into
   <repo>/nostr/crawl-export/, imports the directory through an offline
   node (root CID printed), writes <repo>/nostr/relay-directory.car,
   and optionally publishes /ipns/self at the root (daemon API +
   DHT announce when up, local record otherwise). The export lives in
   cmd/ipfs/crawl_export.c — a separate TU because the node-side headers
   cannot share a unit with crawl.c's c-libnostr headers (duplicate
   struct MultiAddress); the catalog crosses as JSON via
   `ipfs_nostr_crawl_catalog_json()`. CAR round-trip verified: fresh
   repo `dag import` reproduces the root CID.
   Still open: kind-1064 announce on refresh; self-healing relay-set
   selection consumer.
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

## Network graph health — ASmap x crawler (concept, queued)

Bitcoin's ASmap (bitcoin/asmap, consumed by Core for ASN-bucketed peer
diversity → eclipse resistance) has a direct analogue here once the
crawler catalog exists:

- **Relay ASN diversity**: resolve each cataloged relay's IP to an
  autonomous system (asmap.dat prefix lookup, or a small embedded table
  for the relays we actually know). The self-healing relay-set selector
  (phase 3) then maximizes ASN spread — never depend on five relays that
  all live on one provider's network. relay_countries from NIP-11 gives a
  cheap pre-ASN signal.
- **Censorship detection by readback** (dogfood): we already verify our
  own announcements with `ipfs nostr req`. Run the same probe for other
  keys' events a relay claims to serve: if a relay accepts-and-drops
  (the shadow-drop pattern), its health score decays and the selector
  rotates it out. Censorship becomes a measured signal, not a rumor.
- **libp2p side**: apply the same diversity constraint to connected swarm
  peers for bitswap/routing eclipse resistance (go-libp2p has analogous
  peer-diversity machinery; our peerstore can score it).
- **Robust content**: rank 1064/1067 pin confirmations by ASN diversity of
  the pinners (per docs/nip-ipfs.md search ordering) — content pinned on
  N independent networks outraves content pinned N times on one.

Deliverable shape: catalog gains {asn, asn_source, continent} fields; a
`--healthy-set N` selector mode; scores surfaced in --report. Track as a
phase-4 item once NIP-11 serving and event ingest land.

### bitcoin-asmap-quorum review (2026-12-07) — the generator exists

`/Users/Shared/github/bitcoin-asmap-quorum` already produces consensus
asmaps: RIS (RIPE Routing Information Service) BGP snapshots -> collector
claims -> a libp2p gossipsub QUORUM engine votes and finalizes a signed
consensus report + the Bitcoin Core binary asmap (`asmap-codec` crate:
trie + Core text/binary codec; vendored python reference under
`contrib/asmap`). Its `nostr` feature writes `.nostr.json` sidecars, and
`scripts/extract-relay-asmap.py` already bridges toward relay sets.

**Directive (designer, 2026-12-10): clean-room C reimplementation — NO
`bitcoin-asmap-quorum` dependency.** We mine the design and implement it in
C (GNU99) inside c-ipfs using only our existing vendored submodules.
`bitcoin-asmap-quorum` (`crates/asmap-codec`) and Bitcoin Core's
`contrib/asmap/asmap.py` are **read-only design references and differential
test oracles only** — never linked, vendored, or invoked at runtime.

**Status (0.4.15, shipped):** `crawl_lookup_asn` (`nostr/crawl.c`) resolves
crawled relay IPv4s via Team Cymru DNS TXT (`origin.asn.cymru.com`) and
`nostr crawl --export` writes a grouped `asmap.json` into the store CAR
(syd1 cron: hourly `:23`, export `00:41`). That is a point-in-time
IP→origin-ASN lookup for the crawled set — NOT a background daemon and NOT
a full-Internet longest-prefix-match routing table.

**Shipped (clean-room C, `nostr/asmap.c` + `cmd/ipfs/asmap.c`):**
- **128-bit LPM prefix trie + Bitcoin Core binary `asmap.raw` codec** in C
  (GNU99, zero new deps): IPv4 mapped into `::ffff:0:0/96`, order-independent
  longest-prefix-wins insertion, dynamic minimal-size DP instruction encoder
  (`RETURN`/`JUMP`/`MATCH`/`DEFAULT`, LSB-first), validating decoder,
  `ipfs_asmap_remove_cidr` override removal. Verified byte-for-byte against
  `asmap.py` (`to_binary(fill=False)`) on 3 golden vectors + 600/600 random
  IPv4/IPv6 maps under ASan (`test/nostr/test_asmap.h`).
- **CLI:** `ipfs nostr asmap [--prefix-map <cidr,asn.csv>] [--output <json>]
  [--raw <asmap.raw>] [--lookup <ip>]` (`make asmap ASMAP_ARGS='...'`).
  Resolves crawled relay hosts via the local prefix trie first (falling back
  to the catalog's Team Cymru ASN), writes the swarm AS-diversity JSON
  (`<repo>/nostr/asmap.json`), and optionally emits a Bitcoin-compatible
  binary map.

**Remaining (clean-room C build order):**
1. **RIB → prefix→ASN snapshot fetcher in C:** fetch a public RIB/VRP snapshot
   (RouteViews / RIPE RIS MRT or RPKI VRP JSON/CSV) on a daily cron /
   `ipfs nostr crawl --refresh-asmap`; parse minimal MRT RIB / VRP records
   in C into `ipfs_asmap_insert_cidr` so full-Internet maps need no external
   converter.
2. **Catalog fields + `--healthy-set`:** store `{asn, prefix, asn_source,
   artifact_epoch}` per relay; `--healthy-set` maximizes ASN spread and
   flags stale-epoch or ASN-moved relays (routing-shift / hijack signal).

## Companion idea: daemon debug logs over nostr DM (2026-12-08)

Pipe daemon debug output to the repo's nostr identity as NIP-04/44 DMs;
operators fetch them locally with `ipfs nostr req -k 4`. Turns any relay
the daemon can reach into a debug channel for headless/multi-machine runs
(no ssh needed for logs). Requires the `nostr dm` CLI surface first:
kind-4 send/recv over the existing nip04/nip44 primitives (both already
unit-tested; no composed DM flow exists today — no `dm` subcommand, no
DM gate). DM work, in order:
1. `ipfs nostr dm send --to <pubkey> --text <msg> [--nip44] [--relay ...]`
2. `ipfs nostr dm recv [--nip44] [--relay ...]` (decrypt kinds 4/1059 addressed to us)
3. cross-machine gate in test_git_remote_ipfs_mm.sh (BPro -> droplet relay -> M1, readback + decrypt)
4. `c-ipfs nostr logs-pipe [--level debug]` debug-mode companion that DM-s
   the daemon's ring-buffer log lines to a configured pubkey.
