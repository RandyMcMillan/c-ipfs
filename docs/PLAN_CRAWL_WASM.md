# PLAN_CRAWL_WASM — browser crawler on GitHub Pages + decentralized seeders

**Questions from the designer (2026-12-10):**
1. Can we compile the crawler into WASM that runs on GitHub Pages?
2. Does `crawl` have `dig`-type functionality, and how does that help ASMap
   and IP parsing?
3. Can the crawler fetch its relay seed list from our own `c-ipfs` instance
   (e.g. the Docker droplet) instead of centralized GitHub raw lists?

---

## 1. Decentralized seeder list — remove GitHub raw lists (do this first)

**Today:** `crawl_load_bootstrap` (`nostr/crawl.c`) merges 57 embedded seeds,
`<repo>/nostr/relays.yaml`, two GitHub-hosted lists (`bitchat` CSV +
`sesseor` TXT), and the local LMDB catalog.

**What we already have (shipped, running on `syd1`):**
`ipfs nostr crawl --export [--publish]` (`cmd/ipfs/crawl_export.c`) writes
`relays.json` + `index.html` + `asmap.json`, imports the directory into IPFS,
writes `<repo>/nostr/relay-directory.car`, and publishes `/ipns/self` at the
root CID. `syd1` already runs this daily (`00:41` UTC cron), producing
`/root/.c-ipfs/nostr/relay-directory.car` and an IPNS-published directory.

**How a node can pull its seed list from our instance today:**
- IPFS-native (decentralized, content-addressed):
  `c-ipfs cat /ipns/<syd1-peer-id>/relays.json`
- HTTP gateway bootstrap:
  `curl http://209.38.92.146:8080/ipns/<syd1-peer-id>/relays.json`
- Nostr-native: query `ws://209.38.92.146:7777` for relay-list / directory
  events (kind 10002 / 30166 / 1064).

**Work to make it first-class and default:**
1. ✅ **Shipped — `--seeder <source>` (repeatable, up to 16) on `ipfs nostr
   crawl` / `--discover`:** accepts local `relays.yaml` / `relays.json` files,
   `https://.../relays.json`, `http(s)://.../ipns/<id>/relays.json` gateway
   URLs, `/ipfs/<cid>[/relays.json]` and `/ipns/<id>/relays.json` (via the
   running daemon's API when up, else local `/ipfs/` blockstore), and
   `ws(s)://...` (NIP-01 REQ for kinds 10002 / 30166 / 10166). All formats
   pass through `crawl_parse_relay_line` (RFC1918 / CGNAT IPv4 rejected).
2. ✅ **Shipped — signed kind-10002 seed directory on `crawl --export
   --publish`:** `crawl_export.c` emits `relays.yaml` (healthy relays,
   `uptime_pct > 0`, flat `- wss://...` list) alongside `relays.json` +
   `index.html` + `asmap.json` before importing the directory, then signs and
   publishes a NIP-65 kind-10002 event (`r` tags for up to 255 healthy relays,
   score-ordered, signed with `<repo>/nostr.key`) plus a kind-1064 CID
   announcement to `--relay` targets (default `wss://offchain.pub`).
3. **Next — Config `Nostr.Crawler.Seeders`:** default to our IPNS directory +
   embedded seeds first; keep the GitHub lists only as an explicit fallback
   (`--online`) rather than the primary source. Record any deliberate
   bootstrap fallback in `docs/INTEROP.md`.

---

## 2. `dig`-type DNS capability and how it helps ASMap

**What exists in `c-ipfs` today:**
- `ipfs dns <domain>` (`dnslink/dnslink.c`): TXT lookups (`dnslink=...`) via
  `res_query` (`libresolv`).
- `transport/dnsaddr_resolver.c`: `_dnsaddr.<domain>` TXT multiaddr lookups
  for `/dnsaddr/` dial paths.
- `crawl_lookup_asn` (`nostr/crawl.c`): DNS TXT
  `<d>.<c>.<b>.<a>.origin.asn.cymru.com` (Team Cymru IP→origin-ASN).
- `cmd/ipfs/asmap.c`: `getaddrinfo(AF_INET)` + `inet_pton(AF_INET/AF_INET6)`
  + offline 128-bit longest-prefix-match (`ipfs_asmap_lookup`).

**What is missing:** a general `dig`-style resolver (`A`, `AAAA`, `PTR`,
`SRV`, `CNAME`, `TXT`) shared by the crawler and exposed as a CLI verb.

**Why a shared `dns_resolve(name, rrtype)` (with `dnslink/dns_cache.c` TTL
caching) helps the crawler + ASMap:**
1. **Single hostname→IP path:** today `asmap.c` uses blocking `getaddrinfo`
   per relay while `dnslink`/`dnsaddr` use `res_query`. One cached resolver
   avoids duplicate lookups across 3,000+ cataloged relays.
2. **`_dnsaddr` / `SRV` / `PTR` discovery:** find relays advertised under
   `/dnsaddr/` multiaddrs or non-standard ports, and attach reverse-DNS
   (`PTR`) names to catalog records.
3. **Better AS diversity (anti-eclipse / anti-censorship):** Team Cymru
   `origin.asn.cymru.com` gives the origin ASN; adding BGP prefix / upstream
   transit data prevents `--healthy-set` from picking 5 relays in different
   origin ASNs that all transit one upstream provider.
4. **DNS only on miss, LPM offline:** DNS resolves relay *hostnames* to IPs
   once (TTL-cached); every subsequent lookup hits the in-memory `IpfsAsmap`
   trie in ≤128 steps with zero network traffic, and serializes to the
   Bitcoin Core binary `asmap.raw` format (lossless `fill=False`).

Proposed CLI: `ipfs dns resolve [--type A|AAAA|PTR|SRV|TXT|CNAME] <name>`
(backwards-compatible with `ipfs dns <domain>` defaulting to TXT/dnslink).

---

## 3. Crawler in WASM on GitHub Pages

### Browser sandbox reality

- **WebSocket (`wss://`) works cross-origin from GitHub Pages** without CORS
  preflight — so NIP-01 `REQ` discovery (kinds 10002/3/1/6/30166/10166 and
  r-tag harvesting) runs natively in the browser.
- **HTTPS NIP-11 `fetch()` is CORS-gated:** many Nostr relays send
  `Access-Control-Allow-Origin: *` on `application/nostr+json`, but not all.
  Non-CORS relays can be probed via our `syd1` relay/gateway proxy or marked
  "WS-reachable, NIP-11 CORS-blocked" in the UI.
- **POSIX-only pieces do not compile to browser WASM:** LMDB, raw TCP/UDP
  sockets, `libp2p`, `getaddrinfo`, `libcurl`. Do not try to compile all of
  `libipfs.a` for the browser.

### What compiles cleanly to WASM today

- `nostr/asmap.c` (128-bit prefix trie + Bitcoin `asmap.raw` encoder/decoder):
  pure C + `inet_pton`/`inet_ntop` (shim ~20 lines for Emscripten).
- `crawl_parse_relay_line` / `crawl_normalize_url` (line/CSV/YAML/bare-host
  normalization + RFC1918/CGNAT filter).
- jsmn (`repo/fsrepo/jsmn.c`) + r-tag extraction from kind-10002/3 events.

### Recommended architecture (Option A: small C WASM core + JS WebSocket driver)

```
docs/
  index.html                  # live relay directory + ASN-diversity view
  wasm/
    cipfs_crawl.wasm          # asmap trie/codec + URL normalize + jsmn r-tags
    cipfs_crawl.js            # Emscripten glue
    crawler-app.js            # WebSocket REQ driver + fetch(NIP-11) + UI
wasm/
  crawl_wasm.c                # Emscripten exports wrapping nostr/asmap.c
                              # + URL normalization + r-tag parser
```

- **JS driver (`crawler-app.js`)** fetches the seed list from our IPNS
  directory (via public/local IPFS gateway) or embedded 57 seeds, opens
  browser `WebSocket`s to up to N active relays, streams `REQ` until `EOSE`,
  passes event JSON into WASM to harvest `r` tags, probes NIP-11 over CORS
  `fetch`, and calls WASM `ipfs_asmap_insert_cidr` / `ipfs_asmap_lookup` to
  render the ASN-bucketed relay graph and offer a downloadable `asmap.raw`
  (Bitcoin-compatible!).
- **Build:** `emcc -O2 -s WASM=1 -s EXPORTED_FUNCTIONS=... wasm/crawl_wasm.c
  nostr/asmap.c repo/fsrepo/jsmn.c -o docs/wasm/cipfs_crawl.js`.
- **CI (`.github/workflows/pages-crawler.yml`):** `workflow_dispatch` (plus
  nightly/release trigger) builds the WASM bundle, runs a headless Chromium
  smoke test against a local mock WebSocket relay + `syd1`, commits the
  bundle to `docs/wasm/`, and deploys GitHub Pages.
- **Differential gate:** the same C sources are already tested natively in
  `test/nostr/test_asmap.h` and `test_crawl_sources.h`; add a Node.js WASM
  test that feeds the 3 golden `asmap.py` vectors through `cipfs_crawl.wasm`
  and asserts identical bytes to the native binary.

### Alternative (Option B: Rust `wasm-bindgen`)

Write `rust/cipfs-wasm` in Rust (`wasm-bindgen`) for CID/multibase + Nostr
filter types, calling into a `no_std`/alloc port of the ASMap codec. Cleaner
JS/TS types, but duplicates the C engine we just differentially verified —
rejected in favor of compiling the verified C engine directly.
