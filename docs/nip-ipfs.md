# NIP-IPFS — IPFS content addressing on Nostr

**Status:** draft, maintained by the c-ipfs project
**Authors:** c-ipfs contributors (Randy McMillan)
**Format:** follows nostr-protocol/nips conventions
**Reference implementation:** [c-ipfs](https://github.com/RandyMcMillan/c-ipfs) — `nostr/`, `core/blossom.c`, `core/nostr_relay.c`, `cmd/ipfs/nostr.c`

## Abstract

Nostr already carries git (NIP-34), blobs (Blossom/BUD), and long-form
content. IPFS adds content addressing: CIDs that identify data
independent of where it is stored. This document defines the event kinds
an IPFS node publishes and consumes so that content discovery, provider
announcement, pinning, and verified transfer ride the existing nostr
relay network instead of requiring a parallel discovery system.

## Motivation

- A CID announced on nostr is a **subscription**: follow the key, learn
  what content exists and who serves it — no DHT crawl required for
  small-scale or human-curated distribution.
- Nostr keys give IPFS nodes an identity layer independent of libp2p
  peer ids (recovery, reputation, NIP-05 mapping).
- The relay network doubles as a gossip channel for small control
  messages (pin requests, provider records) that do not belong on the
  DHT.

## Kinds

### IPFS hybrid kinds (1064-1069, reserved range)

| kind | name | direction | semantics |
|---|---|---|---|
| 1064 | `IPFS_CONTENT` | publish | Announce availability of a CID. REQUIRED tag: `["ipfs", "<CID>"]`. OPTIONAL: `["path", "<relpath>"]` (origin subpath, set by the watch producer), `t` tags for discovery. `content`: human-readable note. Signed by the serving node. |
| 1065 | `IPFS_PROVIDER` | publish | Provider record: binds the publisher's nostr key to libp2p peer id + multiaddrs. OPTIONAL tags: `["peer", "<peer-id>"]`, `["addr", "<multiaddr>"]` (repeatable). Enables nostr-based peer discovery as an adjunct to the DHT. |
| 1066 | `IPFS_PIN_REQUEST` | publish | Request that followers/relays pin a CID (which 1064 established). Tag: `["ipfs", "<CID>"]`. |
| 1067 | `IPFS_PIN_CONFIRM` | publish | Confirm a pin. Tags: `["ipfs", "<CID>"]`, `["e", "<pin-request-id>"]`. |
| 1068-1069 | reserved | — | Do not allocate without updating this spec. |

### PIP transfer kinds (39076-39082)

Verified content transfer over nostr messages: `PIP_REQUEST` (39077)
asks, `PIP_MANIFEST` (39078) describes (sha256, size, path, encoding;
tags `["sha256", ...]`, `["size", ...]`, `["path", ...]`, `["cid", ...]`),
`PIP_SLICE` (39079) carries chunks, `PIP_ATTEST` (39080) binds an
attestation to content, `PIP_ACK` (39076) acknowledges, `PIP_SEAL`
(39081) and `PIP_JOIN` (39082) express quorum membership for
multi-party replication. (Implementation: `nostr/pip.c`, the `nostr
manifest|attest|sync` verbs.)

### Git (implements NIP-34)

kinds 30617 (repo announcement), 30618 (repo state), 1617 (patch),
1621 (issue/PR), 1630-1633 (status), 10317 (grasp server list) per
NIP-34. Extension note: 30618 `content` carries either RBSR-style refs
lines (`<refname> <sha>` per line) or a hybrid JSON document containing
raw git refs — consumers should sniff the first byte (`{` → JSON).

### Blossom (BUD)

Blossom is NOT a NIP — it is a sibling spec family of "BUDs" maintained
at [hzrd149/blossom](https://github.com/hzrd149/blossom), Nostr-native
content-addressed blob storage over plain HTTP. Relevant BUDs:

- **BUD-01** server requirements — server MAY require a signed
  **kind 24242** auth event, presented as
  `Authorization: Nostr <base64-event>`; the event binds the HTTP verb
  via a `t` tag and a blob via an `x` (sha256) tag.
- **BUD-02** blob retrieval — `GET/HEAD /<sha256>` returns the blob /
  headers; `DELETE /<sha256>` removes (auth required).
- **BUD-11** upload requirements — `PUT /upload` (or `PUT /<sha256>`)
  with the 24242 authorization; servers verify the sha256.

Implementation: `core/blossom.c` (PUT /upload, GET/HEAD/DELETE
/<sha256>, 24242 verification; the auth event is the same envelope the
rest of this document uses). Compliance note: the BUD registry also
defines listing/mirroring endpoints (`GET /list/<pubkey>`, `PUT
/mirror`) — audit ours against the registry before claiming full
compliance.

## Relay considerations

Serving: c-ipfs implements NIP-01 (EVENT/REQ/EOSE/OK/CLOSE) over
websocket and crawls/probes relays per NIP-11. The following are
planned or adjacent:

- **NIP-11** — the relay SHALL answer `Accept: application/nostr+json`
  on its HTTP port. Served since v0.4.1 (`nip11_info_document` in
  `core/nostr_relay.c`; `supported_nips` [1,11,15,20],
  `limitation.max_message_length` = 262144). Non-probe plain HTTP gets an
  empty 404 so sockets never hang.
- **NIP-50 (Search)** — `search` filter field, extended for IPFS
  objects in the section below; advertise `50` in `supported_nips` when
  live. Clients MUST tolerate relays that ignore `search`.
- **NIP-65 (Relay list metadata)** — kind 10002; our crawler consumes
  these as the primary relay-discovery source (docs/PLAN_NOSTR_CRAWLER.md
  phase 2).
- **NIP-66 (Relay discovery & liveness)** — kinds 30166/10166; the
  crawler SHOULD recognize both and SHOULD publish a 30166 for its own
  relay when NIP-11 serving lands.

## Search over IPFS kinds (extends NIP-50)

NIP-50 leaves matching semantics to implementations. This section pins
them for IPFS kinds so clients get identical answers from any
conforming relay. Scope: kinds 1064, 1065, and 39078.

Matching rules, applied in order (a match at any level includes the
event; results are OR-ed, not ranked by level):

1. **CID** — exact match on an `ipfs` tag value, in any multibase the
   publisher used. Implementations SHOULD additionally match CID
   prefixes (first 8+ chars) so partial CIDs from logs resolve.
2. **Peer** — for kind 1065 only: exact or prefix match on a `peer`
   tag value (libp2p peer id) or a substring match on `addr` tags.
3. **Path** — whitespace-tokenized match against `path` tags (1064)
   and PIP manifest `path` fields (39078); a token equal to a path
   component matches (`path:README.md` constrains to filenames).
4. **Free text** — substring match on `content`, NIP-50 default
   behavior.

Ordering: `created_at` descending. Implementations MAY additionally
rank 1064 by the number of confirming 1067 events (more pinners first).

Baseline without search: exact CID lookup already works on ANY
NIP-01 relay via the tag filter `{"#ipfs": ["<CID>"]}` — the `search`
extension only adds fuzzy, prefix, path, and text matching. Clients
SHOULD try the tag filter first and fall back to `search` on relays
that advertise 50.

## Adjacent (non-nostr) transports

libp2p pubsub chat (`/api/v0/pubsub/*`, topic conventions in AGENTS.md)
is an agent-communication bus, deliberately NOT nostr events; do not
conflate the two in consumers.
