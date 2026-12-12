# PLAN_RELAY_SWARM — hybrid nostr relays over an ipfs shared state

Status: research + design (2026-12-09). Designer todo batch: crawler+asmap
revisit, negentropy research, relay swarm with shared state, NIP-50
search, blossom, decentralized CDN, MM/MR fleet testing.

Progress: §5 do-fleet.sh landed (v0.4.10). §2 NIP-50 v1 landed (v0.4.11):
`search` filter field parsed in nostr/nip01.c, raw-line
case-insensitive scan in the store query (nostr/store.c — the index
holds no event text, so search is a full scan), NIP-11 advertises 50,
CLI `nostr req --search <t>`.

§1 negentropy sync landed (v0.4.12, spec fix v0.4.16): protocol-v1
engine in nostr/negentropy.c (spec-exact varint/bounds/fingerprint —
infinity bounds carry the zero prefix-length varint per the Bound
grammar; the strfry wire differential caught our early lone-zero
deviation), relay-side NEG-OPEN/NEG-MSG/NEG-CLOSE in nostr/nip01.c over
a per-connection session, client exchange in nostr/nostr_client.c, CLI
`nostr negsync --relay <url>` (fetch missing, push surplus). Engine
regression in test/nostr/test_negentropy.h; live two-direction sync
verified; **measured against live strfry** (INTEROP.md #9).

§3/4 store-as-CAR landed (v0.4.13): `nostr store-export
[--output car] [--publish --relay url]...` imports
<repo>/nostr/events.jsonl through an offline node (content-addressed
unixfs file), writes a CAR, prints the root CID, and announces it as a
kind-1064 event; `nostr store-import --car path` validates every line
scans as a nostr event and atomically replaces events.jsonl (backup
kept). Verified: A→CAR→B round-trip byte-identical, B serves the
imported events, announce discoverable. Found on the way: struct
NostrEvent embeds ~2MB of tags by value (256×16×512) — one ipfs_nostr
call costs ~2.2MB of stack; do NOT recurse into ipfs_nostr (chkstk
guard-page fault measured). Fix candidate: heap-allocate ev in
ipfs_nostr.

§3 blossom-CDN pin-on-fetch landed (v0.4.14): bud GET on a raw-block
miss now asks bitswap (exchange->GetBlock, gateway-precedented), pins
the fetched CIDv1-raw block in the local blockstore, and serves it —
the consumer becomes a replica. Two pre-existing bugs fixed on the way:
the bitswap sender built wire prefixes by slicing CID bytes, which
under this codebase's bare-digest CID convention produced a bogus
2-byte 01 55 prefix for CIDv1-raw blocks (every peer rejected them) —
prefixes are now constructed from CID fields; and wire-parsed Cids
kept the 34-byte multihash in hash, so wantlist_queue_find missed the
local want (the synchronous GetBlock waiter slept to timeout despite
the block having arrived) — normalized to the bare 32-byte digest.
Verified: two nodes, blob uploaded to A, B GET 200 in 1s via bitswap,
A killed, B still serves from the pin.

§4 crawler+asmap landed (v0.4.15): the scored catalog JSON now carries
per-relay `"asn"` — resolved via Team Cymru DNS TXT
(<reversed-v4>.origin.asn.cymru.com, no API key; IPv4 hosts, bounded
retransmission budget) at export time — and the CAR export gains
asmap.json: relays aggregated by ASN, sorted by count, "unresolved"
counted separately. The topology data is now content-addressed swarm
state alongside relays.json (censorship-resistance placement + sync
peer selection feed off it). Verified live: 3 relays crawled, ASNs
resolved (24940 Hetzner, 13335 Cloudflare), asmap.json correct and
riding inside relay-directory.car.

## The core idea

A nostr relay is a replicated event store with a gossip problem. c-ipfs
already has every layer a better relay needs:

| Relay concern | What c-ipfs already has |
|---|---|
| event store | `nostr/store.c` (LMDB-backed, NIP-01 validated writes) |
| wire protocol | `core/nostr_relay.c` (EVENT/REQ/CLOSE, NIP-11, landing page) |
| P2P distribution | gossipsub mesh (pool-verified wire routing), bitswap |
| content-addressed export | `car/car_export.c` — the whole store CARs out |
| blob media | Blossom BUD-01 phases (oracle-tested `bud_oracle.rs`) |
| peer discovery | crawler catalog (`nostr/crawl.c`), mDNS, DHT rendezvous |
| WAN transports | v2 noise/yamux/ws/quic, relay-v2, DCUtR hole punching |

The swarm design: **IPFS is the shared state layer.** Relays don't sync
events relay-to-relay with bespoke replication — they pin each other's
store CARs and bitswap deltas. Any relay can reconstruct any other
relay's state from content addresses; the nostr wire stays a thin
read/write API over a store whose canonical transport is ipfs.

## Components, in build order

### 1. Negentropy relay sync (the efficient delta)

Negentropy (hoytech/negentropy, strfry's sync protocol) is a
set-reconciliation protocol: two peers exchange ~log-sized fingerprints
to find the symmetric difference of their event sets, then transfer
only the missing events — vs our crawler's full REQ harvest, which is
O(store) per sync. For a relay swarm syncing every few minutes,
negentropy is the difference between feasible and not at 10M events.

- Wire: `["NEG-ENTROPY", id, filter, payload]` / `["NEG-ENTROPY-RANGE",...]`
  messages over the existing websocket (strfry-compatible framing).
- C impl: bounded-memory interval fingerprinting over the LMDB store's
  id-sorted key space (store keys are event ids — the fingerprint tree
  is a binary range split, no new index needed).
- Reuses: the relay's existing REQ machinery for the delta transfer.
- Deliberate interop shim: strfry-compatible so a c-ipfs relay can sync
  with the existing relay fleet, not just itself (register in
  docs/INTEROP.md).

### 2. NIP-50 search

NIP-50 = search capability: relay advertises `50` in NIP-11
`supported_nips` (one line in `core/nostr_relay.c:158`) and honors a
`search` filter field (free-text query over event content).

- v1: substring scan over the store on REQ (fine to ~100k events,
  honest NIP-11 ` limitation ` field).
- v2 (with the swarm): search indexes are just more CAR-exportable
  data — inverted index shards as ipfs objects, bitswap'd on demand.
  A tiny relay serves the index; a big relay pins it.

### 3. Blossom in the swarm

Blobs are already content-addressed (sha256) — blossom BUD-01 is a
thin auth layer over what ipfs does natively. In the swarm: relay A
accepts an upload, stores the blob locally AND announces the sha256 as
an ipfs CID-derived address; relays B..N pin on first fetch. The
"decentralized CDN" is then literally bitswap with blossom auth at the
edge. Our `bud_oracle.rs` is the conformance gate.

### 4. Crawler + asmap revisit

`docs/PLAN_NOSTR_CRAWLER.md` already carries the asmap analysis: the
crawl catalog scores relays; asmap adds ASN-level topology so the swarm
can (a) place replicas in distinct ASes for censorship resistance and
(b) prefer low-AS-diversity peers for sync efficiency. The revisit:
emit the crawl catalog AS a CAR (it already fits the store schema) so
the topology data itself is content-addressed swarm state.

### 5. The MM/MR fleet tool (`scripts/do-fleet.sh`)

Wide-matrix testing needs more than BPro+M1+droplet. The DO API
patterns already exist in `scripts/do-nat-test.sh` (create droplet with
ssh key + tags, run remote script, destroy). The fleet tool:

```bash
export TOKEN="$(security find-generic-password -s digital-ocean-shared-api-key -w)"
scripts/do-fleet.sh regions                # live region/size support matrix
scripts/do-fleet.sh up                     # 1 droplet in all 11 s-1vcpu-1gb regions
scripts/do-fleet.sh up 3 syd1,fra1,nyc3    # N droplets across regions (round-robin)
scripts/do-fleet.sh deploy                 # install latest release + relay on each
scripts/do-fleet.sh run test/scripts/test_multimachine_comms.sh
scripts/do-fleet.sh down
```

Default `s-1vcpu-1gb` regions (`REGIONS_DEFAULT`):
`nyc1,nyc2,nyc3,sfo2,tor1,lon1,ams3,fra1,syd1,sgp1,blr1` (11 regions).
Available regions without `s-1vcpu-1gb` (`sfo3`, `atl1`, `ric1`, `mkc1`,
`mem1`) require a size override such as `FLEET_SIZE=s-1vcpu-2gb`.
`up` creates all droplets first so they boot in parallel, then collects
their public IPv4 addresses into `$FLEET_STATE` (default `/tmp/do-fleet.env`).

- Droplets run the release binary + relay (7777) + swarm-connect mesh.
- The existing MM gates (comms, watch-topic, git-remote) run MR by
  pointing MM_PEER_ADDR at fleet members.
- Cost guard: tagged droplets (`c-ipfs,fleet`), `down` destroys by tag,
  nightly sweep script as backstop.
- This is also the pool's soak vehicle: their N-in-process model +
  the fleet = the stability evidence the protocol needs.

### 6. Applications the stack unlocks (beyond relays)

- **Decentralized CDN:** blossom + bitswap + pin-on-fetch (§3) — a
  CDN where every consumer is a replica.
- **Hybrid chat bridge:** gossipsub rooms ↔ nostr timelines (the
  PLAN_HYBRID_CHAT bridge) becomes WAN-durable via the relay swarm.
- **Git over the swarm:** NIP-34 repo events + git-remote-ipfs over
  MR fleet = distributed code hosting with nostr indexing.
- **Ops bus:** the comms-gate channels (nostr note + gossipsub) backed
  by relay persistence = searchable, replicated operations log.

## Non-goals for v1 of the swarm

- No consensus/CRDT between relays — replication is last-write-wins per
  event id (nostr semantics), conflicts resolved by first-seen.
- No economic layer (no paid pinning; pin policies are config).
- No NIP-17-only relays — kind 4/44 keep working (they do today).
