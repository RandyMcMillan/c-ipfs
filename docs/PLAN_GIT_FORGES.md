# PLAN_GIT_FORGES — Radicle (`rad://`) and GRASP / gitworkshop.dev

Status: research + phased plan (2026-12-10).
References:
- Radicle Heartwood protocol guide: <https://radicle.dev/guides/protocol/>
- Radicle updates / security disclosures: <https://radicle.dev/>
- gitworkshop.dev: <https://gitworkshop.dev/> and <https://gitworkshop.dev/about>
- NIP-34 + GRASP ecosystem (`ngit`, `gitworkshop`): <https://github.com/DanConwayDev/gitworkshop>
- Local reference fork: `../gnostr/ngit` and `../gnostr/git-helpers`

## 1. What Radicle Heartwood actually is

Radicle (Heartwood, v1.10.3 at time of writing) is a sovereign P2P code
forge built on plain Git plus three Radicle-specific layers:

1. **Identity & repository naming**
   - Node ID (NID): Ed25519 public key encoded as `did:key:z6Mk…`.
   - Repository ID (RID): Git blob SHA-1 of the canonical JSON identity
     document stored at `refs/rad/id`, base58btc-encoded as
     `rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5`.
   - The identity document lists delegate DIDs and a signature `threshold`
     required to advance the canonical default branch.
2. **Storage layout & `rad://` URLs**
   - One bare Git repository per RID under `<storage>/<rid>`.
   - Each peer's refs live in a Git namespace:
     `refs/namespaces/<nid>/refs/{heads,tags}/…`.
   - Signed refs live at `refs/rad/sigrefs` (a signed blob listing every
     ref + OID in that peer's namespace).
   - Social artifacts ("Collaborative Objects", COBs) are Git commit-DAG
     CRDTs under `refs/cobs/xyz.radicle.{issue,patch,id}/…`.
   - `rad://<rid>[/<nid>]` is resolved by `git-remote-rad`: with a NID it
     reads/writes that peer's namespace; without one it resolves the
     canonical delegate-threshold state.
3. **Network wire protocol**
   - Bespoke P2P gossip (Node Announcement, Inventory Announcement, Refs
     Announcement) over **Noise XK** (static key = NID).
   - Git fetch/upload-pack streams are multiplexed as frames inside the
     same Noise XK session.
   - Hardcoded bootstrap nodes: `iris.radicle.network`, `rosa.radicle.network`.

### Security caveat (2026)

On 2026-09-23 Radicle disclosed a severe network-protocol vulnerability in
which private repositories could be sent in cleartext; the transport
encryption section of the official protocol guide is currently removed
pending a protocol fix. Radicle also disclosed a signed-references
vulnerability in March 2026. Any native wire implementation would be
chasing a moving, recently-broken bespoke protocol.

## 2. Should c-ipfs implement `rad://`?

**Recommendation: do NOT reimplement Radicle's bespoke Noise XK gossip
wire protocol in C.** We already have a stronger, multi-implementation
stack for every layer Radicle built by hand:

| Radicle layer | Existing c-ipfs equivalent |
|---|---|
| `did:key` Ed25519 node identity | libp2p PeerID + Nostr secp256k1 npub |
| Noise XK + custom framing | libp2p v2 Noise + Yamux / QUIC / WSS |
| Inventory & Refs gossip | NIP-34 kinds 30617/30618 + gossipsub + NIP-77 Negentropy |
| Multiplexed Git fetch | `git-remote-ipfs` / `git-remote-ipns` + CAR over Bitswap/HTTP |
| COB Git-DAG CRDTs (issues/patches) | NIP-34 patches/issues/PRs + `docs/PLAN_GIT_NOTES_CHAT.md` |

**Do build a bridge instead (Phase R1, small and useful):**

- A `rad://` import/export verb (`c-ipfs git rad-import <path-or-url>`)
  that reads a local Radicle storage repo (`<storage>/<rid>`), verifies
  `refs/rad/sigrefs` and the `refs/rad/id` RID self-hash, snapshots the
  canonical + namespace refs into a CAR, and announces it as NIP-34
  kind 30617 + kind 1064.
- Optionally a thin `git-remote-rad` shim that delegates to an installed
  `radicle-node` HTTP daemon when present (never reimplementing its wire
  protocol), so `git fetch rad://…` can fall back to IPFS seeds when all
  Radicle seeds are offline.
- Borrow two Radicle ideas that fit our design cleanly:
  1. **Signed-refs verification** on every git snapshot (`sigrefs` ↔
     NIP-34 kind 30618 signed state + signed git notes).
  2. **Delegate-threshold canonical refs** (maps naturally onto our PIP
     quorum kinds 39081/39082 and `docs/BFT_TIME.md` consensus notes).

## 3. What gitworkshop.dev + GRASP + `../gnostr/ngit` already do

- **NIP-34** defines the collaboration events: 30617 (repo announcement,
  including `clone` URLs and `maintainers`), 30618 (repo state), 1617
  (patch), 1621 (issue/PR), 1630–1633 (status), 10317 (GRASP server list),
  plus `nostr://<npub|nip05|naddr>/<identifier>` clone URLs.
- **GRASP** ("Git Relays Authorized Signed Pushes") is a single origin
  that serves BOTH a Nostr WebSocket relay and Git smart-HTTP
  (`https://<host>/<npub>/<repo>.git`). Pushes authenticate with a NIP-98
  kind 27235 `Authorization: Nostr <base64>` event signed by a maintainer
  key listed in the repo's kind 30617 announcement.
- **gitworkshop.dev** is a browser client over NIP-34 + GRASP: sparse,
  bandwidth-efficient repo browsing, issues, PRs, code review, and
  multi-server redundancy with no GitHub account.
- **Our `../gnostr` fork** (`gnostr-ngit` + `gnostr-git-helpers`) already
  has:
  - `ngit` + `git-remote-nostr` (`nostr://` URL parsing, GRASP detection,
    Happy Eyeballs RFC 8305, adaptive relay timeouts, LMDB caches);
  - `git-remote-blossom`, `git-remote-nostr`, `git-remote-ipfs`,
    `git-remote-pkarr`, `git-remote-tor`;
  - `gnostr-legit` PoW-mined commits + NIP-13/NIP-34 event composition.

## 4. Gap analysis — what c-ipfs already has vs what is missing

Already in c-ipfs (shipped and tested):

- `git-remote-ipfs` and `git-remote-ipns` in both C and Rust
  (`rust/cipfs/src/git_remote_engine.rs`), multi-machine tested.
- NIP-34 event kinds documented in `docs/nip-ipfs.md` (30617, 30618,
  1617, 1621, 1630–1633, 10317).
- Blossom BUD-01 (`core/blossom.c`) differential-tested against
  `blossom-rs` (`rust/cipfs/tests/bud_oracle.rs`).
- NIP-01/11/50/65/77 relay + crawler + CAR store snapshots + Bitswap
  pin-on-fetch.

Missing if we want gitworkshop-class functionality in c-ipfs:

1. **GRASP server endpoint on the c-ipfs relay (highest leverage).**
   Serve `/<npub>/<repo>.git/info/refs`, `git-upload-pack`, and
   `git-receive-pack` from a bare repo under `<repo>/git/<npub>/<name>.git`.
   Verify kind 30617 maintainer membership and kind 27235 `Authorization:
   Nostr` on push. On accepted push, export a CAR snapshot, pin it, and
   publish kind 30618 + kind 1064 so every push becomes content-addressed
   and Bitswap-replicable.
2. **`nostr://` clone resolution in `git-remote-ipfs` / `cipfs git`.**
   Resolve kind 30617 via our own Nostr client, prefer `ipfs://` / gateway
   CAR URLs in `clone`, and fall back to GRASP HTTPS URLs.
3. **Browser git explorer on `docs/wasm/` (Phase B tie-in).**
   Combine the WASM DAG-CBOR/CAR codec with a JS git object reader (or
   WASI git) against GRASP smart-HTTP or `/ipfs/<root>/` gateway paths —
   the same bandwidth-efficient sparse browsing gitworkshop.dev does,
   but backed by content-addressed snapshots.
4. **Interop gate against `ngit` / `ngit-grasp` and Radicle.**
   Differential test: `ngit` push → c-ipfs GRASP → `git clone` via
   `git-remote-ipfs`; and Radicle `rad` repo → `rad-import` → CAR → Kubo
   `ipfs dag get` / `ipfs cat`.

## 5. Sequenced plan

- **Phase R1 (research → small bridge):** document + implement
  `rad-import` of a local Radicle storage RID (verify `refs/rad/id` SHA-1
  → `rad:<base58>` and `refs/rad/sigrefs`, export CAR, publish 30617/1064).
- **Phase G1 (GRASP read path):** serve `info/refs` + `git-upload-pack`
  from `<repo>/git/<npub>/<name>.git` alongside NIP-11 on the relay HTTP
  listener; announce kind 30617 `clone` URLs.
- **Phase G2 (GRASP push path):** kind 27235 NIP-98 auth + kind 30617
  maintainer check on `git-receive-pack`; post-receive CAR snapshot +
  kind 30618/1064 publish.
- **Phase G3 (`nostr://` + browser + interop):** `nostr://` resolution in
  `cipfs` git helper; `docs/wasm/` repo browser over gateway/GRASP;
  CI interop gate against `../gnostr/ngit` and `blossom-rs`.
