# c-ipfs Rust workspace

Safe Rust bindings, CLI tools, and the ratatui dashboard over
[`libipfs.a`](../docs/EMBEDDING.md) (the merged C engine). Plan and binding
contract: [`docs/PLAN_BINDINGS.md`](../docs/PLAN_BINDINGS.md) §1 and
[`docs/PLAN_TUI.md`](../docs/PLAN_TUI.md).

## Crates

- [`cipfs`](cipfs/) — safe RAII wrapper (`Node`, `Subscription`, nostr
  helpers) plus the CLI binaries. Default feature `cli` adds `clap` for the
  `cipfs` bin; `--no-default-features` keeps the library free of external
  crate dependencies. `tui` is optional.
- [`cipfs-sys`](cipfs-sys/) — raw FFI declarations. Its `build.rs` uses the
  repo-root `libipfs.a` (or `CIPFS_LIB_DIR`), or downloads and
  sha256-verifies the pinned release archive for consumers.

## Install

Prebuilt release binaries (macOS arm64/x86_64, Linux x86_64/arm64) via
`cargo-binstall` — no C toolchain needed:

```bash
cargo binstall cipfs
```

Or build from source against a local `make libipfs.a`:

```bash
make -C rust build
make -C rust test
```

## Binaries

| Binary | Feature | Purpose |
| --- | --- | --- |
| `cipfs` | `cli` (default) | `clap` CLI aligned with C `c-ipfs`: `version`, `init`, `id`, `add`, `cat`, `run`, `nostr note`, `nostr dm send/recv`, `tui` |
| `cipfswatch` | default | Filesystem watcher mirroring `c-ipfswatch` |
| `cgnostr` | default | Nostr event builder/signer aligned with `c-gnostr` |
| `git-remote-ipfs`, `git-remote-ipns` | default | Rust git remote helpers (`ipfs://`, `ipns://`; staged as `*-rs` in release tarballs) |
| `cipfs-tui` | `tui` | Standalone alias for `cipfs tui` (no `clap` needed; not shipped in release tarballs yet) |

`repo-path` arguments fall back to `IPFS_PATH`, matching the C CLI and Kubo.
Embedders can set `default-features = false` to drop `clap` and keep the
library dependency-free (`cipfs` → `cipfs-sys` only).

## TUI (`--features tui`)

![cipfs-tui Node tab](../docs/screenshots/tui-node.png)

Node, Swarm, Pubsub, and Logs tabs with severity/source log filters,
follow mode, wire counters, and a `?` keybind overlay.

```bash
cargo run --features tui --bin cipfs -- tui <repo-path> --online
cargo run --features tui --bin cipfs -- tui --demo --tab pubsub
cargo run --features tui --bin cipfs -- tui --screenshot ../docs/screenshots
```

- `--tab <1-4|node|swarm|pubsub|logs>` selects the initial tab (numbers
  match the `1`–`4` hotkeys; names are case-insensitive).
- Keys: `Tab` / `1`–`4` switch tabs, `j`/`k` scroll, `l`/`s`/`f` filter and
  follow logs, `?` toggles help, `q` or `Ctrl+C` quits (terminal state is
  always restored).
- `--demo` uses a deterministic fixture (no swarm or relay required).
- Regenerate `docs/screenshots/tui-*.{svg,png,txt}` locally:

```bash
make -C rust tui-screenshots
```

  (`rsvg-convert` from `librsvg2-bin` produces the PNGs.) In CI, dispatch
  the **TUI Screenshots** workflow (`ref` + `commit` inputs) to render,
  upload an artifact, and commit updated screenshots with `[skip ci]`.

## Test gates

```bash
make -C rust bindings-check
make -C rust test
cargo test --manifest-path rust/Cargo.toml --workspace --features tui
```

`rust.yml` runs these against the pinned released `libipfs.a` on Ubuntu and
macOS, plus a stock-runner `cargo binstall` consumer smoke test.
