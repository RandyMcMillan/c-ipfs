# PLAN_CLANG_FORMAT — incremental C style & static-analysis alignment

**Goal:** bring the C (GNU99) tree to `.clang-format` and `.clang-tidy`
without a flag-day reformat or mixing whitespace churn into functional
commits.

**Rules (binding):**
1. **Style-only commits never carry functional changes.** Every burn-down
   commit is `style(<module>): apply .clang-format` and touches only that
   module's `.c`/`.h` files.
2. **One module per commit.** Keeps review trivial (`git diff -w` shows only
   brace/spacing normalization) and lets us bisect any tooling surprise.
3. **Ratchet first, burn down second.** New/edited C files are held to
   `.clang-format` from day one via `githooks/pre-push`; untouched legacy
   modules are exempt until their turn.
4. **Submodules keep their own style.** `c-libp2p`, `c-multiaddr`,
   `c-multihash`, `c-protobuf`, `boringssl`, `libwebsockets`, `secp256k1`,
   `lmdb`, `c-libnostr`, and `thirdparty/` are out of scope for the parent
   `.clang-format` (the hook excludes `thirdparty/`, and `git diff` never
   descends into submodule worktrees).

---

## Phase 0 — configs + Make targets (DONE, `76b2676`)

- `.clang-format`: C mode, tabs for indentation (`IndentWidth = TabWidth = 8`,
  `UseTab: ForIndentation`), `PointerAlignment: Left` (`char* p`), K&R braces
  (`Attach`), `SortIncludes: Never` (include order is load-bearing across
  legacy libp2p vs c-libnostr), `ColumnLimit: 0` (no reflow of long
  protobuf/crypto lines), `ReflowComments: false`.
- `.clang-tidy`: C-only `bugprone-*`, `cert-*-c`, `clang-analyzer-*`,
  `misc-*`, `readability-*` checks; `WarningsAsErrors: ''` while triaging.
- `make format`, `make format-check`, `make lint` (default to uncommitted
  `.c`/`.h` files, or `FILES='...'`).

## Phase 1 — pre-push ratchet (`githooks/pre-push`)

- `make hooks` sets `git config core.hooksPath githooks` (worktree-safe;
  `.git` here is a gitfile).
- On `git push`, `githooks/pre-push` runs `clang-format --style=file
  --dry-run --Werror` on `.c`/`.h` files changed vs `@{u}` (plus uncommitted
  and untracked C files), then runs `scripts/clang_format_token_check.py`
  (~8s, C pushes only) to prove the local `clang-format` version preserves
  every C token, string/char literal, and `#define` directive.
- Missing `clang-format` fails with an install hint; `SKIP_FORMAT_HOOK=1`
  bypasses the whole hook and `SKIP_TOKEN_CHECK=1` skips only the 8s
  whole-tree token pass.
- Verify on every burn-down commit: `make format-check FILES='...'` exits 0.

## Phase 2 — baseline + burn-down order

Measure remaining violations per module (`make format-check FILES="$(git
ls-files '<module>/*.c' '<module>/*.h'"`), then land one style-only commit
per module, smallest/least-contended first so open feature branches rebase
cleanly:

1. **Leaf / low-churn modules:** `util/`, `rbsr/`, `journal/`, `flatfs/`,
   `multibase/`, `ipld/`, `blocks/`, `car/`, `cid/`, `pin/`, `datastore/`,
   `crypto/`.
2. **Mid-size modules:** `dnslink/`, `path/`, `security/`, `commands/`,
   `merkledag/`, `unixfs/`, `namesys/`, `transport/`, `routing/`,
   `bitcoin/`.
3. **Nostr + bitswap + repo:** `nostr/` (also normalizes the few Allman
   function braces in `nostr/crawl.c` and `cmd/ipfs/crawl_export.c` to the
   repo's dominant K&R), `exchange/`, `pubsub/`, `repo/`, `importer/`.
4. **Large / high-traffic:** `core/`, `ffi/`, `cmd/`, `main/`, `test/`.

**Per-commit gate:** `make format-check FILES='<module files>'` →
`python3 scripts/clang_format_token_check.py` (proves 100% token, string/char
literal, and `#define` equivalence across all 418 first-party C/H files —
guards JSON format strings and wire protocol tags) → `make all -j8` →
`cd test && ./test_ipfs` (background; quick gate `./test_ipfs --quick` for
leaf modules, full battery before the phase completes). Commit immediately
on green.

## Phase 3 — `clang-tidy` burn-down (real bugs, separate from style)

`make lint` already flags real issues (e.g. `blocks/block.c:76` passes
`size_t buffer_length` to `protobuf_decode_field_and_type(..., int
buffer_length, ...)` and passes `buffer_length` instead of `buffer_length -
pos` on loop iterations > 0). Fix these as **functional `fix(...)`
commits**, never inside `style(...)` commits:

1. `blocks/`, `cid/`, `car/`, `crypto/` narrowing + bounds findings.
2. `cert-err33-c` / `bugprone-unused-return-value` on allocation and I/O.
3. `clang-analyzer-unix.Malloc` / `MismatchedDeallocator` lifetime findings.
4. Once a module is warning-free, add it to a `LINT_STRICT_MODULES` list
   with `--warnings-as-errors='*'` so regressions fail `make lint`.

## Phase 4 — CI enforcement

- Add a lightweight `format-check` job to `.github/workflows/ci.yml` running
  `githooks/pre-push`'s changed-files check against `origin/master` on every
  push/PR (Ubuntu `clang-format` package, no Docker needed).
- After Phase 2 completes, switch the CI job to whole-tree
  `clang-format --dry-run --Werror` over `git ls-files '*.c' '*.h'`
  (excluding `thirdparty/`), and add `make lint` to the advisory CI job.
