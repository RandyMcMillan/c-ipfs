# PLAN_BLOSSOM — Blossom/BUD support in c-ipfs

Reference implementation reviewed: `blossom-rs` 0.6.1 (vendored at
`../blossom-rs`, crates.io: `blossom-rs`, `blossom-server`, `blossom-cli`,
`blossom-lfs`). Our implementation: `core/blossom.c` (BUD-01 upload,
BUD-02 list, BUD-03 delete, tombstones + last-write-wins descriptor map).

## blossom-rs protocol surface

Routes (`blossom-rs/src/server/mod.rs`): `PUT /upload` (BUD-01),
`GET /list/{pubkey}` (BUD-02), `GET/HEAD/DELETE /{sha256}` (BUD-03),
`PUT /mirror` (BUD-04), `PUT /media` (media-processing extension),
`GET /upload-requirements` (BUD-06), `GET /status`, `GET /health`.
Side routers: NIP-96 file storage, NIP-34 git server (`blossom-nip34`),
admin, optional S3-compat / iroh.

Auth (`blossom-rs/src/auth/mod.rs`): kind 24242 (BUD-01) OR kind 27235
(NIP-98) on every protected route; strict binding via verify_unique_tag:
`server` (= configured base URL), `u` (full request URL), `method`
(uppercase), optional `x` (payload hash); expiration + future-dated checks.

Mirror SSRF guards (`fetch_mirror_blob`): http/https only, credentials
rejected, DNS-resolved with EVERY address checked against blocked ranges
(loopback/private/link-local), redirect cap, max-bytes.

## Gap analysis (ours vs blossom-rs)

| Area | blossom-rs | our core/blossom.c |
|---|---|---|
| BUD-01 upload | yes | yes (raw block / unixfs for large) |
| BUD-02 list | yes, public | yes, public |
| BUD-03 delete | yes, auth t=delete + x bound | yes, tombstones + LWW map |
| BUD-04 mirror | yes + SSRF guards | MISSING |
| BUD-06 upload-requirements | yes | MISSING |
| /status, /health | yes | missing |
| auth tag binding | server/u/method unique-enforced | only t/x/expiration — no server/u/method binding (replayable across methods/URLs) |
| NIP-98 alt auth | yes (kind 27235) | no (24242 only) |
| /media, NIP-96, NIP-34 | yes | no — deferred |

## Phases (C, no new deps — curl already linked)

1. ✅ **BUD-06 + ops + auth hardening** (done)
   - `GET /upload-requirements`: `{max_size: 67108864, allowed_types: [],
      require_auth: true}` (empty allowed_types = all, per blossom-rs
      `mime_allowed`).
   - `GET /health` → 200 `{}`; `GET /status` → `{blobs,total_bytes,uploads,users}`
     from the descriptor map (map_stats).
   - `auth_verify` enforces blossom-rs `verify_blossom_auth_bound`:
     unique-once 2-element tags for t/x(when bound)/expiration/server/u/
     method, bound to Host + X-Forwarded-Proto + full target (query
     included); validity window created_at∈[now−60s,now+30s],
     expiration≤created_at+120s. Fixtures updated (generator emits
     server/u/method; expiration now+110).
2. ✅ **BUD-04 mirror** (done) — `PUT /mirror`, body `{"url":...}`, auth
   t=mirror (no x binding, mirroring blossom-rs). SSRF guards ported 1:1:
   per-hop scheme allowlist (http/https) + userinfo reject, getaddrinfo
   with EVERY address checked against the blossom-rs blocklist, manual
   redirect loop (cap 4) re-validating each hop, connect 5s / total 60s,
   size ceiling (write-callback abort). Stores via store_blob, returns
   standard BlobDescriptor. NOTE: every local address is in the blocklist
   by design — positive round-trip needs a public origin
   (MIRROR_ORIGIN_URL / CIPFS_MIRROR_ORIGIN_URL); registered as INTEROP
   shim #8.
3. ✅ **Oracle tests** (done) — `rust/cipfs/tests/bud_oracle.rs` gains
   `blossom_ops_and_mirror_guards`: upload-requirements shape, health,
   status keys, strict-binding negative (wrong-x upload → 401), mirror
   guard negatives (loopback/userinfo/scheme/private-range → 400,
   unauthenticated → 401), env-gated positive. Shims #7/#8 registered in
   docs/INTEROP.md.

## Deferred (documented, not planned yet)

- NIP-98 alternative auth (kind 27235).
- `/media` processing pipeline.
- NIP-96 router.
- NIP-34 git server — overlaps the git-remote-ipfs helper; do
  git-remote-ipfs first. `blossom-lfs` 0.6.1 (Git LFS daemon over Blossom
  with chunking + lock support) is the reference for the LFS upgrade path;
  our missing BUD-04 mirror blocks interop with it today.
