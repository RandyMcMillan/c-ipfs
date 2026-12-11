# Bindings & builds plan — wasm / rust / swift + interop + gh-pages

Status 2026-12-06 (REVISITED, evening): the ground firmed up under this
plan today —

- `libipfs.a` ships per release (v0.2.4+), cosign-signed, with `.sha256`
  sidecars, link+run gated on all three platforms. Since the HAS_LSQUIC
  merge fix it carries BoringSSL + lsquic, i.e. it is a **C++ archive**:
  consumers on Darwin add `-lc++`, Linux `-lstdc++` (plus `-lpthread
  -lresolv -lm -lcurl -lz -lssl -lcrypto`, three frameworks on macOS —
  the exact line is in docs/EMBEDDING.md).
- The gnostr-pool consumer VERIFIED the shipped darwin-arm64 asset
  end-to-end (54 symbols / 0 core missing / full behavior sequence, 0
  FAILs — recorded in their notes on 92f604101b). The crate's build.rs
  below encodes exactly what they proved by hand.
- **The rust crate is now on the v1 critical path**: PLAN_V1 §3 makes
  "gnostr-pool swap executed" a v1 gate, and the crate is the swap's
  vehicle. rust/ goes first, definitively.
- Release binaries are static + wss-capable (per-flavor lws TLS); the
  release announce publishes checksums to nostr every tag — a second,
  out-of-band channel a build.rs COULD cross-check (optional, not
  required; sha256 + cosign suffice).

The FFI surface remains the fixed contract: the pool's 54-symbol list,
machine-parsed by `test/scripts/gen_pool_differential.py` and diffed
against kubo's Go FFI as control. Every binding below wraps THAT one
artifact — one C core, many skins, one interop pattern.

The interop pattern (already proven by the pool differential):

1. a machine-readable contract (the 54-symbol list) every binding
   generates/checks against — no hand-copied extern blocks drifting;
2. a behavior sequence run through the binding (init repo → start node →
   pubsub roundtrip between two in-process nodes → gateway/api fetch);
3. a cross-implementation control where one exists (kubo FFI, helia,
   a live c-ipfs daemon).

## 1. rust/ — the `cipfs` crate (first; gnostr-pool is the consumer)

- `cipfs-sys`: bindings over `include/ipfs/ffi/ffi.h`. Generate from the
  same parsed contract as `gen_pool_differential.py` (not bindgen against
  the whole header — the contract IS the 54 symbols; bindgen can come
  later for the long tail). `build.rs` locates `libipfs.a`:
  `CIPFS_LIB_DIR` env → local `make libipfs.a` → download the pinned
  release asset + verify against its `.sha256` (cosign verify optional).
  Link emission (proven by the pool's manual verification of the shipped
  asset): `rustc-link-search` at the unpack dir, `rustc-link-lib=static=ipfs`,
  then `pthread resolv m curl z ssl crypto`, plus `stdc++` on Linux /
  `c++` on macOS (the archive carries BoringSSL C++), plus
  `SystemConfiguration`/`CoreFoundation`/`Security` frameworks on macOS.
  A post-build smoke in the crate's CI runs `ipfs_ffi_version()` — the
  same link+run gate the release uses, one layer up.
- `cipfs` (safe wrapper): `Node` (start/stop, `Drop`), pubsub
  (`publish`/`subscribe`/`next` — document the post-unsubscribe `-1`
  vs kubo `0` semantic), repo init, api addrs, `run_command_on_node`,
  `add_static`, `get_logs` drain.
- Versioning: crate version tracks the c-ipfs release (`0.2.x`).
- Interop gate: a `cargo test` running the same behavior sequence the
  differential harness emits, plus the existing
  `test/scripts/test_pool_differential.sh` unchanged as the C-level
  control. gnostr-pool swap = replace their `src/lib.rs` extern block
  with a `cipfs` dependency; their gates (`cargo test --workspace`,
  ffi_mesh, smoke) are the consumer proof.
- CI: `rust.yml` — fmt/clippy/test on the three platforms, linking the
  release asset on tags and a source-built archive on PRs.
- Publish: git-tag dependency for the pool first; crates.io once the
  surface stops moving.

## 2. wasm/ — Phase A now (unblocked: #28 CAR done 2026-12-02)

Phases per `docs/PLAN_LONGTAIL.md` §7 (codec kit → WASI node → browser
node); §7 stays the canonical phase text. What changes now:

- **Phase A starts**: emcc codec kit — cid, multihash, multibase, varint,
  dag-pb, dag-cbor, unixfs reassembly, CAR reader. Files per §7:
  `wasm/Makefile`, `wasm/exports.c`, `wasm/cipfs-codec.mjs`.
- **Interop gate**: `helia/wasm-codec-test.mjs` cross-checks the wasm
  outputs against `@multiformats/cid`, `@ipld/dag-cbor`, `@helia/unixfs`
  over shared fixtures (repo manifest CIDs + kubo-generated blocks);
  runs beside the helia compat suite in CI (`emscripten/emsdk` pinned
  docker image for the build leg).
- **Release**: `cipfs-codec_<ver>_wasm.tar.gz` (.wasm + .mjs + d.ts)
  becomes a release asset — cosign-signed like every archive.
- Phases B (WASI node under wasmtime) / C (browser node) stay behind
  the native long tail per §7, revisited once A proves the toolchain.

## 3. swift/ — cross-platform SwiftPM package (see docs/PLAN_SWIFT.md)

Canonical plan: **`docs/PLAN_SWIFT.md`** (researched 2026-12-10).

- **Phase S1 (macOS)**: release workflow lipos arm64 + x86_64 `libipfs.a`
  into a Developer-ID-signed, notarized, cosigned XCFramework;
  `swift/Package.swift` consumes it via `.binaryTarget` (url + checksum
  bumped per release alongside the Homebrew formula).
- **Phase S2 (Linux glibc + musl)**: Swift-on-Linux is a first-class
  swift.org toolchain (Ubuntu 22.04+, Debian 12+, Fedora 41+, AL2023,
  RHEL 9) — distribute via SwiftPM `artifactbundle` (Swift 6.1+) with a
  `systemLibrary` + `CIPFS_LIB_DIR` fallback, and probe the Static Linux
  SDK (musl) against `libipfs_*_linux_musl_amd64`.
- **Phase S3 (Windows / Android)**: Windows 10+ has official SwiftPM +
  SourceKit-LSP; gated on shipping a Windows `libipfs.a` release leg
  (MSYS2/MSVC ABI match required).
- **Phase S4 (iOS, decision point)**: ios-arm64 + simulator slices need
  every vendored dep cross-built for iOS (boringssl/lws/lmdb have cmake
  iOS paths; lsquic/QUIC likely out). Only when an iOS consumer exists.
- **Interop gate**: `swift test` behavior sequence, plus a swift-node ↔
  c-ipfs-daemon Bitswap fetch (the daemon is the control).

## 4. Interop test matrix

| binding | contract check | behavior sequence | cross-impl control |
|---|---|---|---|
| rust    | 54-symbol presence | cargo test | kubo Go FFI (existing differential) |
| wasm A  | exported-fn list   | mjs test runner | helia / @multiformats / @ipld |
| swift   | module-map symbols | swift test | c-ipfs daemon (bitswap fetch) |

- Promote the contract from "parsed out of the pool's lib.rs" to a
  checked-in `bindings/contract.json` that all three generators consume;
  the pool's lib.rs remains a *consumer* of the contract, not its source.
- The kubo-middle chain test and multi-machine suites stay native-only.

## 5. GH Pages

- Deploy pipeline is green (the v0.2.2 push self-recovered the parked
  `deploy-pages` failure — transient, as suspected).
- The wasm codec kit's demo — browser-side `repo.car` inspector, §7's
  killer demo — deploys through the existing `ipfs-gh-pages` reusable
  action as a new overlay input next to `include_tui`; the pages
  workflow pulls the signed wasm bundle from the release assets.
- Later: render `docs/EMBEDDING.md` / `docs/SIGNING.md` into the site.

## Sequencing

1. **rust/ crate + cargo gate** — the gnostr-pool swap is the payoff, the
   contract/differential already exist, and PLAN_V1 §3 makes the swap a
   v1.0.0 gate. This is the next bindings work, full stop.
2. **wasm Phase A + helia codec gate** — then the pages demo overlay.
3. **swift Phase 1** — reuses the release-asset automation pattern from
   the Homebrew formula (per-release url+checksum bump).
4. Decision points: wasm B/C, swift iOS, crates.io publish.

Standing constraints: every new archive joins the release's cosign +
sha256 + nostr-announce pipeline automatically; every deliberate
accommodation for another implementation registers in `docs/INTEROP.md`
in the same commit.
