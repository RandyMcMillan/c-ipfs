# PLAN_SYNC — strategies from `brig` (sahib/brig) mapped onto c-ipfs

Source reviewed at `/Users/Shared/github/brig` (master @ 52ca6c26).
brig = distributed & secure file sync with simplified-git versioning on
IPFS (Go, AGPLv3 — we adopt strategies, not code). Relevant because our
`sync`/`commit`/`log`/`checkout` CLI is the same product shape (folder
snapshots on IPNS) and git-remote-ipfs currently ships whole-snapshot
bundles.

## What brig does that we don't (ordered by value)

1. **The "bright" sync algorithm** (`catfs/vcs/sync.go`). 4 stages:
   - *Move marking*: iterate "ghosts" (tombstones left by deleted/moved
     nodes); a ghost with a content-sibling = a MOVE, without = a DELETE.
   - *Mapping*: walk both merkle trees in parallel; same hash = same
     subtree → skip wholesale. Only divergent subtrees are compared.
   - *Resolving*: classify each pair (added / removed / moved / both-
     changed-compatible / both-changed-conflict / type-change).
   - *Handling*: apply with a per-conflict strategy.
   Value for us: move/delete propagation + merkle-pruned diff = our
   `ipfs sync` transfers only changed subtrees instead of whole trees
   (the folder-level equivalent of git-remote-ipfs' bundle snapshot).
2. **Conflict strategy taxonomy** (`vcs/resolve.go`): `marker`
   (write both + a `.conflict` marker file), `ignore` (keep ours),
   `embrace` (take theirs). Small, complete vocabulary — adopt verbatim
   as the `ipfs sync --conflict=` option.
3. **Depth-partitioned pinning under quota** (`catfs/repin.go`): three
   zones — newer than `min_depth`: always pinned; between min/max:
   quota candidates (unpinned LRU-style oldest-first past quota); older
   than `max_depth`: unpinned for sure. Our pin module has no quota
   policy — this is a concrete, proven shape.
4. **Layered streaming** (`catfs/mio/`): pagecache → compress(lz4) →
   encrypt(NaCl secretbox) → content-defined chunking. The encryption
   layer fits brig's private-sync threat model, NOT ours (content-
   addressed plaintext is the point of a public IPFS/blossom stack) —
   skip. Compression: zlib is already linked; optional per-block
   compression is a future `unixfs` variant flag, low priority.
5. **Content-defined chunking** (buzhash/rabin via go-ipfs chunker): our
   importer is size-based (256K?) — a 1-byte insert shifts every
   subsequent CID. A small pure-C buzhash CDC (~64KiB target) gives
   insert-stable chunking. NOTE: changes CIDs (kubo has the same
   tradeoff with its rabin chunker) — ship as an `--chunker=buzhash`
   option, never the default, for kubo CID parity.
6. **FUSE mount** (`fuse/`): folder-as-filesystem. Later; blocked on
   daemon stability anyway (public-swarm SEGV finding).

## Not useful for us (and why)

- brig's own remote RPC protocol (`net/`, capnp over libp2p with
  authrw): we already have gossipsub + nostr channels + the kubo RPC
  surface; a third RPC adds surface without capability.
- Staging-area model (index): our commit is snapshot-based like
  `ipfs sync`; staging adds UX complexity for little gain at our scale.
- Metadata DB (SQLite via storm): we already persist to LMDB.

## Phases

1. **P1 — `ipfs sync` diff engine**: ghost tombstones + merkle-pruned
   tree diff + conflict strategies (`marker|ignore|embrace`,
   `--conflict=` flag) between two commit heads. Transfers changed
   subtrees only. This subsumes the "snapshot every fetch" weakness
   noted in git-remote-ipfs' docs for folder-sized data.
2. **P2 — pin quota**: repin partition (min_depth / quota candidates /
   max_depth) + `ipfs repo gc` honoring it.
3. **P3 — CDC chunker option**: buzhash in the importer behind a flag,
   INTEROP.md shim entry (kubo parity holds for the default size
   chunker only).
4. **P4 — FUSE mount**: revisit after daemon stability findings close.
