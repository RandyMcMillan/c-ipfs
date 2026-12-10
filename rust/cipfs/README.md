# cipfs

Safe Rust API over [`cipfs-sys`](../cipfs-sys) — embed a c-ipfs node
(C, GNU99, Kubo-conformant) in-process: repo init, libp2p swarm, pubsub,
bitswap, IPNS, and the nostr hybrid surface, all behind managed RAII
wrappers.

The heavy lifting lives in `libipfs.a`, built from the
[c-ipfs](https://github.com/RandyMcMillan/c-ipfs) tree (local builds via
`CIPFS_LIB_DIR`, or the pinned release archive downloaded + checksum-
verified by `cipfs-sys`'s build script). See the repo's
`docs/EMBEDDING.md` for the full consumer contract, `docs/PLAN_KEYS.md`
for key management, and `docs/SECURITY_AUDIT.md` for the audit register.

Binaries shipped from this crate: `cipfs`, `cipfswatch`, `cgnostr`, plus
`git-remote-ipfs` / `git-remote-ipns` (staged as `git-remote-ipfs-rs` /
`git-remote-ipns-rs` in release tarballs; install via `cargo binstall cipfs`
— no compile). `cipfs-tui` is feature-gated (`--features tui`) and not
shipped yet.

## CLI (`cipfs`)

`cipfs` uses `clap` (default feature `cli`; disable with
`default-features = false` for a zero-external-dependency library build)
and mirrors the deterministic C `c-ipfs` verbs (gated by
`tests/alignment.rs`): `version`, `init`, `id`, `add`, `cat`, `run`, plus
`nostr note`, `nostr dm send`/`recv` (NIP-04 kind 4, kind 44, and NIP-59
kind 1059 gift wrap), and `tui` (with `--features tui`). `<repo-path>`
falls back to `IPFS_PATH`.

## Embedding

```rust,no_run
let repo = std::env::temp_dir().join("my-node");
cipfs::init_repo(&repo)?;
let node = cipfs::Node::start(&repo, false)?;
println!("peer: {}", node.peer_id()?);
node.stop()?;
# Ok::<(), cipfs::Error>(())
```

## TUI (`--features tui`)

![cipfs-tui Node tab](https://raw.githubusercontent.com/RandyMcMillan/c-ipfs/master/docs/screenshots/tui-node.png)

`cipfs tui` (and the standalone `cipfs-tui` alias) is the ratatui dashboard
(`docs/PLAN_TUI.md`): Node, Swarm, Pubsub, and Logs tabs with severity/source
log filters, follow mode, wire counters, a `?` keybind overlay, and
`q` / `Ctrl+C` quit (terminal state is always restored).

- Run against a repo: `cargo run --features tui --bin cipfs -- tui <repo-path> [--online]`
- Start in a specific tab: `cipfs tui <repo-path> --tab <1-4|node|swarm|pubsub|logs>`
- Explore with deterministic demo data (no swarm needed): `cipfs tui --demo`
- Headless export of all tabs + help: `cipfs tui --screenshot <dir>`
- Regenerate the docs screenshots (`docs/screenshots/tui-*.{svg,png,txt}`):
  `make -C rust tui-screenshots` (PNG conversion uses
  `rsvg-convert` from `librsvg2-bin`), or dispatch the **TUI Screenshots**
  workflow in GitHub Actions (`ref` + `commit` inputs).
