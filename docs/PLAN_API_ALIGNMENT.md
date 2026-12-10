# PLAN_API_ALIGNMENT — FFI (54) -> safe `cipfs` (40) -> CLI / HTTP vs Kubo

**Audit date:** 2026-12-10 (`master` after `017768d`).
**Goal:** every `ipfs_ffi_*` export has a safe, memory-checked `cipfs` Rust
wrapper; every Kubo-compatible CLI verb and `/api/v0/*` endpoint we expose
matches Kubo v0.43.0 argument semantics (including `/ipfs/<cid>` paths,
ephemeral `tcp/0` ports, and pin/add defaults).

## 1. FFI → safe `cipfs` coverage (54 exports: 40 wrapped, 14 raw)

Verified by cross-referencing `ipfs_ffi_*` definitions in `ffi/ffi.c`
against `ipfs_ffi_*` references in `rust/cipfs/src`:

| Unwrapped FFI symbol | What it does | Safe `cipfs` plan |
|---|---|---|
| `ipfs_ffi_init_repo_networked` | Init repo + online config | `Node::init_networked(path, bootstrap)` convenience constructor (today callers use `init_repo_with_config`) |
| `ipfs_ffi_node_id` | Full `ipfs id` JSON (peer id, pubkeys, addrs, agent) | `Node::id() -> Result<NodeIdentity>` (serde-free struct; parse manually like `repo_paths`) |
| `ipfs_ffi_block_stat` | Block size + multihash stat | `Node::block_stat(&cid) -> Result<BlockStat>` |
| `ipfs_ffi_unixfs_add_bytes_with_progress` | Streaming add with byte-progress callback | `Node::add_bytes_with_progress(data, impl FnMut(u64, u64))` via `extern "C"` trampoline + `catch_unwind` |
| `ipfs_ffi_git_init` / `git_open` / `git_repo_free` / `git_repo_head` / `git_clone` | Embedded git repo init/open/head/clone (5 symbols) | `cipfs::git::GitRepo` RAII handle (`Drop` calls `git_repo_free`) or fold into `git_remote_engine` |

Notes:
- `ipfs_ffi_free_string` / `ipfs_ffi_free_buffer` ARE used internally by the
  safe wrapper's RAII guards (not counted as public wrappers).
- `ipfs_ffi_libp2p_host_*` (5 symbols: `new`, `close`, `connect`,
  `listening_addrs`, `peer_id`) ARE referenced in `rust/cipfs/src` (the
  standalone v2 host helper); confirm a public safe constructor is exported
  rather than `pub(crate)`.
- **Memory-safety gate:** any callback-taking wrapper (`add_bytes_with_progress`,
  `pubsub`) must guard against unwinding across FFI and must not hold a Rust
  borrow across a blocking C call that can re-enter the callback.

## 2. CLI alignment vs Kubo v0.43.0

- **Done (2026-12-10):**
  - `clap` CLI behind default `cli` feature (`--no-default-features` stays
    zero-dependency), `-h` short vs `--help` verbose `long_about`.
  - `cipfs tui` subcommand (`cipfs-tui` alias), `--tab <1-4|name>`.
  - `add` / `cat` / `run` `override_usage` shows `[<REPO>]` optionality.
  - Relative/canonical repo paths + `EEXIST` empty-dir tolerance +
    refuse-non-empty-datastore guard (`e3da85c`).
  - `.ipfsignore` parity (trailing `/`, `//`, nested files, `--no-ignore`)
    across C `add`, `ipfswatch`, and Rust `cipfswatch` (`09de2f0`).
  - Ephemeral `Swarm tcp/0` + `API tcp/0` return live bound ports (`2439230`).
- **Remaining CLI gaps:**
  - `cipfs add -r <dir>` / `-Q` (`--quiet`) flags (today `add` takes a single
    file; `ipfs add` supports recursive directories and `-Q`).
  - `cipfs pin add|rm|ls`, `cipfs files ...` (MFS), `cipfs stats repo|bw`.
  - `cipfs config <key> [value]` direct verb (today via `cipfs run config`).
  - `cipfs dns resolve --type A|AAAA|PTR|SRV|TXT` (see `PLAN_CRAWL_WASM.md`).

## 3. HTTP `/api/v0/*` alignment vs Kubo

- **Done (2026-12-10):** `pin/add` and `pin/rm` accept `/ipfs/<cid>` and
  `/ipns/<cid>` prefixes as well as bare CIDv0/CIDv1 (`017768d`).
- **Known HTTP gaps:**
  1. **MFS `/api/v0/files/*`** — not implemented. Blocks `gnostr`'s
     `git-helpers/src/ipfs_backend.rs` (`files/read`, `files/write`) unless
     we switch `gnostr` to `git_remote_engine` (recommended in
     `PLAN_GNOSTR_MIGRATION.md`).
  2. **`/ipfs/<cid>` path-prefix acceptance across remaining verbs** —
     audit `cat`, `ls`, `block/get`, `block/stat`, `dag/get`, `get`, `refs`,
     `name/publish` so all accept `/ipfs/<cid>` uniformly (not only bare CIDs).
  3. **Loopback-only API bind** — intentional security policy
     (`core/api.c` refuses non-loopback binds for the writable CoreAPI);
     documented deviation from Kubo, registered in `docs/INTEROP.md`.

## Suggested execution order

1. Wrap the 6 non-git raw FFI symbols (`node_id`, `block_stat`,
   `init_repo_networked`, `unixfs_add_bytes_with_progress`) + `GitRepo` RAII
   (14/14 safe coverage).
2. Uniform `/ipfs/<cid>` argument decoding helper across HTTP verbs.
3. `cipfs add -r`/`-Q` + `pin`/`config`/`stats` CLI verbs.
4. Decide MFS (Option A `git_remote_engine` vs Option B `/api/v0/files/*`).
