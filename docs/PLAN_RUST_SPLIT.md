# PLAN_RUST_SPLIT — move `rust/` into its own repository (`RandyMcMillan/cipfs-rs`)

**Question from the designer (2026-12-10):** revisit moving `./rust` to its
own repo for restructuring (`cipfs` + `cipfs-sys` convention).

**Naming:** GitHub repository is **`RandyMcMillan/cipfs-rs`**; the crates on
crates.io keep their existing names **`cipfs`** and **`cipfs-sys`** (and
`cipfs-tui` if split out later) — `-rs` distinguishes the repo, not the crate.

**Recommendation:** **Yes — split it out, immediately after `v0.4.22` is
published and verified.** Do not split before `v0.4.22` ships: the tag is
already cut locally and `syd1` is waiting on a green `Release` run.

---

## 1. Why split (and the trade-off)

**Benefits:**
- **Standard Rust `-sys` layout:** standalone `RandyMcMillan/cipfs-rs`
  workspace (`cipfs-sys` raw FFI + `cipfs` safe API/CLI + `cipfs-tui`
  ratatui dashboard) with its own docs.rs, semver, CI matrix, and release
  cadence.
- **Decouple release trains:** today every Rust TUI/README tweak forces the
  full C lockstep bump (`VERSION`, `rust/Cargo.toml`, `rust/cipfs/Cargo.toml`,
  `rust/cipfs-sys/build.rs`, `rust/Cargo.lock`, `tui_render.rs`,
  `docs/screenshots/*`). After the split, `cipfs` releases independently
  against a pinned `LIBIPFS_RELEASE`.
- **Faster downstream loop for `gnostr-pool` and `github_mcp_agent`:**
  `cargo test` in `cipfs` downloads a prebuilt `libipfs.a` instead of
  building BoringSSL/lsquic/lws/LMDB/secp256k1 submodules.
- **Restructuring headroom:** separate embedder library from CLI/TUI bins,
  finish the 14 raw FFI wrappers (`docs/PLAN_API_ALIGNMENT.md`), and iterate
  on the ratatui TUI without touching C tags.

**Trade-off:** `libipfs.a` becomes a **cross-repo binary contract**. A Rust
change that needs a new FFI export must land in `c-ipfs` first, ship in a C
release, and then bump `LIBIPFS_RELEASE` in `cipfs-sys`. Mitigation:
`CIPFS_LIB_DIR` + a `build-from-source` feature keep local co-development
one command away.

---

## 2. Current coupling points (verified in tree)

1. **`rust/cipfs-sys/build.rs:15-95`** — already downloads and SHA-256-verifies
   `libipfs_<LIBIPFS_RELEASE>_<os>_<arch>.tar.gz` from
   `RandyMcMillan/c-ipfs` releases when `CIPFS_LIB_DIR` is unset and
   `../../libipfs.a` is absent. Only the repo-root fallback ties it to
   `c-ipfs`.
2. **`rust/cipfs/tests/alignment.rs:16-30`** — already honors `CIPFS_BIN_DIR`;
   falls back to `../../main/ipfs` and `../../cmd/c-gnostr/c-gnostr`.
3. **Version lockstep (`AGENTS.md` Releases)** — 9 files bumped together;
   `rust/cipfs/tests/tui_render.rs` hardcodes the version string.
4. **`.github/workflows/release.yml:616-670` (`publish-crates`)** — publishes
   `cipfs-sys` then `cipfs` from `rust/` on C tags; build legs compile the 3
   Rust bins into the C tarballs (`bin/cipfs`, `bin/cipfswatch`, `bin/cgnostr`).
5. **`Cargo.mk` + `rust/Makefile`** — root make wrapper (`build`, `test`,
   `test-alignment`, `tui-screenshots`, `publish-dry-run`); TUI screenshots
   land in `docs/screenshots/`.
6. **`cargo-binstall` metadata (`rust/cipfs/Cargo.toml:22-37`)** — points at
   `RandyMcMillan/c-ipfs` release assets.

---

## 3. Phased migration

### Phase 0 — ship `v0.4.22` first (blocker)
Push `c-multiaddr` → `c-libp2p` → `c-ipfs` + `v0.4.22`; confirm `Release`
assets exist and `syd1` converges (`docs/INFRA.md`).

### Phase 1 — decouple in-place (non-breaking commits in `c-ipfs`)
1. `cipfs-sys/build.rs`: add opt-in `CIPFS_BUILD_FROM_SOURCE=1` (or
   `build-from-source` feature) for compiling `../..`; keep pinned release
   download as the default whenever `libipfs.a` isn't prebuilt.
2. `alignment.rs`: when `../../main/ipfs` is absent, skip cleanly unless
   `CIPFS_BIN_DIR` is set (CI sets it from the pinned `c-ipfs` release).
3. Replace hardcoded TUI version strings with `env!("CARGO_PKG_VERSION")`
   so `tui_render.rs` and screenshots stop riding C patch bumps.
4. Add `rust/.github/workflows/ci.yml` (path-filtered) proving `rust/`
   builds and passes all oracle suites using **only** the downloaded
   `libipfs.a` + `CIPFS_BIN_DIR` — a dry run of standalone CI.

### Phase 2 — create `RandyMcMillan/cipfs-rs` with history
1. `git subtree split --prefix=rust -b rust-split` (preserves full `rust/`
   history) → push to the new repo.
2. Restructure the new repo:
   - `Cargo.toml` workspace (`cipfs-sys`, `cipfs`; later `cipfs-tui`).
   - Absorb `Cargo.mk` into a standalone `Makefile`.
   - Add `AGENTS.md` (Rust conventions, `LIBIPFS_RELEASE` pin rule, oracle
     test policy) and `docs/EMBEDDING.md` consumer notes.
   - Move TUI screenshot workflow + `docs/screenshots/` generation here
     (all TUI work is Rust/ratatui-only per standing rule).

### Phase 3 — standalone CI & release in `cipfs`
- `ci.yml`: `cargo test --workspace --all-features` against the pinned
  `libipfs.a`, plus `wire_oracle` (rust-libp2p), `bud_oracle` (blossom-rs),
  `nostr_oracle`, and `alignment` (with `CIPFS_BIN_DIR` from `c-ipfs`).
- `release.yml`: build/sign/notarize Rust bins (`cipfs`, `cipfswatch`,
  `cgnostr`, `cipfs-tui`), publish `cipfs_<ver>_<os>_<arch>.tar.gz`, run
  `cargo publish -p cipfs-sys` then `-p cipfs`, and fire a Nostr DM receipt
  on success/failure (same pattern as `c-ipfs`).
- Update `[package.metadata.binstall]` URLs to `RandyMcMillan/cipfs-rs`.

### Phase 4 — cut over `c-ipfs` (one clean commit)
- Remove `rust/`, `Cargo.mk`, `rust`/`rust-test` targets, `publish-crates`,
  and Rust build steps from `release.yml` (C tarballs keep the 3 C bins +
  `git-remote-ipfs`; `libipfs_*.tar.gz` remains the C embed artifact).
- Point `README.md` / `AGENTS.md` to `RandyMcMillan/cipfs-rs` for Rust, TUI,
  crates.io, and `cargo binstall`.
- Update `homebrew-randymcmillan` formula/cask to pull Rust bins from
  `cipfs` releases (or ship separate `cipfs` formula/cask).

### Phase 5 — restructure inside `cipfs`
- Split crates: `cipfs` (zero-default-dep embedder lib), `cipfs-cli`
  (`cipfs`, `cipfswatch`, `cgnostr`, `git-remote-ipfs`), `cipfs-tui`
  (ratatui dashboard).
- Close the 14 raw FFI exports (`docs/PLAN_API_ALIGNMENT.md`).
- **Green-light `gnostr-pool` migration** once `cipfs` 0.5.x passes the
  multi-machine matrix against `syd1`.

---

## 4. Versioning after the split

- `c-ipfs` stays on `0.4.x` → `0.5.0` (C stack + `libipfs.a`).
- `cipfs` starts at `0.5.0` (breaking change: new repo, new release asset
  URLs, `cipfs-sys 0.5.0`); `cipfs-sys` exposes `LIBIPFS_VERSION` so
  mismatched `libipfs.a` pins fail at build time with a clear message.
- Existing `cipfs 0.4.x` / `cipfs-sys 0.4.x` on crates.io remain untouched
  (never yank published versions).
