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

kind 24242 auth events per the Blossom spec (HTTP BUD operations:
PUT/GET/HEAD/DELETE `<sha256>`). Implementation: `core/blossom.c`.

## Relay considerations

Serving: c-ipfs implements NIP-01 (EVENT/REQ/EOSE/OK/CLOSE) over
websocket and crawls/probes relays per NIP-11. The following are
planned or adjacent:

- **NIP-11** — the relay SHALL answer `Accept: application/nostr+json`
  on its HTTP port (currently the documented missing inch).
- **NIP-50 (Search)** — `search` filter field. Our LMDB event store
  (per-relay keyspace) is the natural backend for a constrained search
  over kinds 1064/1065: match `content` + `ipfs` tag prefixes, advertise
  `50` in `supported_nips` when live. Clients MUST tolerate relays that
  ignore `search`.
- **NIP-65 (Relay list metadata)** — kind 10002; our crawler consumes
  these as the primary relay-discovery source (docs/PLAN_NOSTR_CRAWLER.md
  phase 2).
- **NIP-66 (Relay discovery & liveness)** — kinds 30166/10166; the
  crawler SHOULD recognize both and SHOULD publish a 30166 for its own
  relay when NIP-11 serving lands.

## Adjacent (non-nostr) transports

libp2p pubsub chat (`/api/v0/pubsub/*`, topic conventions in AGENTS.md)
is an agent-communication bus, deliberately NOT nostr events; do not
conflate the two in consumers.
