# PLAN_SWIFT — cross-platform `./swift/` package over `libipfs.a`

Status: research + plan (2026-12-10). Supersedes the brief sketch in
`docs/PLAN_BINDINGS.md` §3.
Platform facts verified against <https://www.swift.org/platform-support/>
and the Swift 6.x Static Linux SDK / SwiftPM artifact-bundle support.

## 1. Goal

Ship `./swift/` as a cross-platform Swift Package Manager package
(`Cipfs`) that embeds the same `libipfs.a` (`ipfs_ffi_*`, see
`docs/ARCHITECTURE_HYBRID.md`) used by `cipfs-sys`/`cipfs` in Rust — one C
core, Swift idioms (`async`/`await`, `AsyncStream`, `Data`, `actor`).

## 2. Cross-platform Swift in 2026 — what is real today

| Target | Swift tools + SwiftPM | Deploy min | `libipfs.a` asset today | Notes |
|---|---|---|---|---|
| **macOS** (arm64 + x86_64) | ✓ | 13.0 | `darwin_arm64`, `darwin_amd64` | Phase S1 — XCFramework `binaryTarget` |
| **Ubuntu / Debian / Fedora / Amazon Linux / RHEL** (x86_64 + arm64) | ✓ (incl. SourceKit-LSP) | Ubuntu 22.04, Debian 12, Fedora 41, AL2023, RHEL 9 | `linux_amd64`, `linux_arm64` | Phase S2 — artifactbundle or `systemLibrary` |
| **Linux musl (Alpine / static)** | via Static Linux SDK | musl | `linux_musl_amd64` | Phase S2b — pairs with Swift's musl Static Linux SDK |
| **Windows** (x86_64) | ✓ (Windows 10+) | 10.0 | **none yet** (`windows-probe.yml` only) | Phase S3 — blocked on a Windows `libipfs.a` release leg |
| **Android** (API 28+) | deploy-only (official SDK artifactbundle) | 9 (API 28) | none yet | Phase S3 decision — NDK cross-build of vendored deps |
| **iOS / tvOS / watchOS / visionOS** | deploy-only from macOS | iOS 16, tvOS 16, watchOS 9, visionOS 1 | none yet | Phase S4 decision — only when a consumer exists |

Key correction to the old §3 note: Swift-on-Linux and Swift-on-Windows are
first-class swift.org toolchains with SwiftPM and SourceKit-LSP in 2026;
only **binary artifact packaging** differs from Apple platforms.

## 3. Packaging `libipfs.a` for SwiftPM

### 3.1 Apple platforms — signed XCFramework (`.binaryTarget`)

1. Download `libipfs_<ver>_darwin_arm64.tar.gz` and
   `libipfs_<ver>_darwin_amd64.tar.gz` (already built and link-gated per
   release).
2. `lipo -create` both `lib/libipfs.a` into one universal archive.
3. Stage `Headers/` (`include/ipfs/ffi/ffi.h` + umbrella header +
   `module.modulemap`) and run `xcodebuild -create-xcframework`.
4. Sign with Developer ID, notarize/staple where applicable, zip, and
   publish `libipfs_<ver>_xcframework.zip` with `.sha256` + cosign
   `.sig`/`.pem` + Nostr announcement.
5. `swift/Package.swift` declares `.binaryTarget(name: "LibIPFS",
   url: ..., checksum: ...)`; the release workflow bumps the URL and
   `swift package compute-checksum` output in the same automation pass as
   the Homebrew tap.

### 3.2 Linux (and later Windows / Android) — `artifactbundle` or `systemLibrary`

- **Swift 6.1+ `artifactbundle`:** publish
  `libipfs_<ver>_swift.artifactbundle.zip` containing `info.json`
  (schema `1.0`) mapping Swift target triples
  (`x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu`,
  `x86_64-unknown-linux-musl`) to `lib/libipfs.a`, `Headers/`, and
  `Modules/module.modulemap`. SwiftPM exposes it as a `binaryTarget` on
  non-Apple hosts just like an XCFramework on macOS.
- **Universal fallback (`systemLibrary` + `CIPFS_LIB_DIR`):** a
  `systemLibrary(name: "CIPFSFFI", path: "Sources/CIPFSFFI")` target with
  a `pkgConfig` / `CIPFS_LIB_DIR` lookup (the exact resolution order of
  `rust/cipfs-sys/build.rs`: env override → repo `libipfs.a` → verified
  release download). This works on every Swift 6.x toolchain today and
  keeps local development zero-download when building inside `c-ipfs`.

### 3.3 The C shim + link line (where cross-platform builds usually break)

`libipfs.a` is a **C++ archive** (BoringSSL + lsquic). The shim target
must emit the platform link line from `docs/EMBEDDING.md`:

- **Darwin:** `-lc++ -lpthread -lresolv -lm -lcurl -lz` +
  `SystemConfiguration`, `CoreFoundation` (and `Security` when Keychain
  is used). Frameworks use `.when(platforms: [.macOS, .iOS])`.
- **Linux (glibc):** `-lstdc++ -lpthread -lresolv -lm -lcurl -lz`
  (BoringSSL is inside `libipfs.a`; `-lssl -lcrypto` are no-ops).
- **Linux (musl static):** same libraries built for musl; `libcurl` must
  be the static musl build (already proven in our Alpine release leg).
- **Windows:** MSVC/MinGW ABI must match how `libipfs.a` was compiled
  (MSYS2 `libcurl-devel` vs vcpkg) — do not mix MinGW `libipfs.a` with an
  MSVC Swift toolchain without a C ABI shim DLL.

The shim also owns all C-memory transitions so Swift code never calls
`free()` directly:
- `char*` → `String` → `ipfs_ffi_free_string`
- `(uint8_t*, size_t)` → `Data` → `ipfs_ffi_free_buffer`
- `ipfs_ffi_last_error()` captured **immediately** on failure before any
  other FFI call can overwrite it.

## 4. Swift 6 API & concurrency design

- **Handles:** opaque `UInt64` node/subscription handles wrapped in
  `public final class CipfsNode: @unchecked Sendable` with `deinit`
  calling `ipfs_ffi_node_stop` (idempotent, once-only via `NSLock` or an
  internal `Mutex` in Swift 6.2 `Synchronization`).
- **Blocking FFI off the cooperative pool:** `ipfs_ffi_*` calls are
  synchronous C calls. `node_start`, `unixfs_cat`, `pubsub_next`, and
  relay queries must run on a dedicated `DispatchQueue` (bridged with
  `withCheckedThrowingContinuation`) — never directly on Swift's
  cooperative thread pool, or a few blocked `pubsub_next` calls starve
  the process.
- **PubSub as `AsyncStream`:** `subscribe(topic)` spawns a reader task
  calling `ipfs_ffi_pubsub_next(sub, timeout_ms: 250, ...)` in a loop,
  yielding `Data` and checking `Task.isCancelled`; cancellation calls
  `ipfs_ffi_pubsub_unsubscribe` (`-1` from `pubsub_next` after
  unsubscribe is normal termination, matching the crate semantics).
- **Configuration & safety:** `initRepo(path:config:)` takes an Encodable
  config struct serialized to JSON for `ipfs_ffi_init_repo_with_config`
  (use `/ip4/127.0.0.1/tcp/0` per node — never share tcp/4001 across
  in-process nodes because of `SO_REUSEPORT`). HTTP API defaults to
  loopback-only.
- **Surface parity target:** `Node` (start/stop/peerID/listeningAddrs/
  connect/swarmPeers), `UnixFS` (`add`/`addWithProgress`/`cat`),
  `Blocks` (`put`/`get`/`stat`), `PubSub`, `API`/`Gateway`, `Nostr`
  (keygen, sign/verify, NIP-04/44 DMs, NIP-59 gift-wrap, relay pub/query),
  and `Logs` (`ipfs_ffi_get_logs` drain).

## 5. Phased plan and interop gates

- **Phase S1 — macOS (`macos-latest`, arm64 + x86_64):**
  - `swift/Package.swift`, `Sources/CIPFSFFI` (modulemap + shim),
    `Sources/Cipfs/{Node,UnixFS,Blocks,PubSub,Nostr,Errors}.swift`.
  - `swift test`: the shared behavior sequence (version → init repo with
    `tcp/0` → start two in-process nodes → connect → pubsub round-trip →
    UnixFS add/cat → gateway/API fetch).
  - **Cross-implementation control:** Swift node fetches a multi-chunk
    UnixFS file from a running `./main/ipfs daemon` over Bitswap
    (`swift-node ↔ c-ipfs daemon`), plus `libp2p` wire check.
  - Release workflow job builds + signs + notarizes the XCFramework,
    runs `swift test` against the packaged artifact (not just the local
    build), and attaches `libipfs_<ver>_xcframework.zip` + checksum +
    cosign signature.
- **Phase S2 — Linux glibc + musl (`ubuntu-latest` + Alpine container):**
  - Install Swift 6.x on `ubuntu-latest`; publish
    `libipfs_<ver>_swift.artifactbundle.zip` and run the same `swift test`
    behavior sequence on `linux_amd64` (and `linux_arm64` runner).
  - Static musl probe with the Swift Static Linux SDK against the musl
    `libipfs.a` (gated on musl static libcurl availability in the SDK).
- **Phase S3 — Windows / Android (decision point):**
  - Requires shipping `libipfs_<ver>_windows_amd64` (MSYS2/MinGW or MSVC)
    and/or an NDK cross-build first; reuse `windows-probe.yml` and
    `docker-cross.yml`.
- **Phase S4 — iOS (decision point):**
  - Only when an iOS consumer exists: cross-build BoringSSL, LMDB, and
    libwebsockets for `ios-arm64` + simulator (lsquic/QUIC likely off;
    TCP/Noise/Yamux + WSS sufficient).

## 6. Reference: `gnostr/xcode` and `gnostr/scripts/xcode-*.sh`

Reviewed `../gnostr/xcode/` (2026-12-10): the directory currently holds only
an empty `.gitkeep`, while `../gnostr/scripts/xcode-build.sh` and
`../gnostr/scripts/xcode-signing-error.sh` document the Xcode projects and
signing pitfalls the `gnostr` effort planned around (`xcode-gnostr-relay`,
`xcode-gnostr-p2p`, `AppWithTool`, `swift-universal`, `git-mac-ios`). Those
`.xcodeproj` trees are not present in the working tree, so there is no
existing Swift binding code to import — but their build/signing scripts
carry four lessons we adopt directly:

1. **Isolate `-derivedDataPath` per project/configuration/action.** Use
   `swift/.build/xcode/<slice>/<Debug|Release>/<build|test>` (mirroring
   `xcode-build.sh`'s `$DERIVED_DATA_ROOT/$project/$CONFIGURATION/$action`)
   so concurrent macOS/iOS CI legs never clobber shared DerivedData or
   pick up stale module caches.
2. **Separate build destinations from test destinations.** Build with
   `generic/platform=macOS` and `generic/platform=iOS Simulator`; run
   tests against a concrete simulator UDID discovered at runtime via
   `xcrun simctl list devices available -j` (prefer an iPhone runtime,
   fall back to any available iOS simulator). Never copy
   `xcode-build.sh`'s hardcoded `platform=macOS,id=00008103-…` test
   destination — that UDID only exists on one workstation.
3. **Pre-build native slice script + split Mac/iOS test schemes.** Keep
   XCFramework assembly in a standalone script (`swift/scripts/build-xcframework.sh`,
   the analogue of `xcode/*/build.sh`) invoked before `xcodebuild`, and
   give macOS and iOS their own test schemes/targets (`CipfsMacOSTests`,
   `CipfsIOSTests`) so `swift test` and `xcodebuild test` share fixtures.
4. **Keychain preflight before signing.** Before `codesign` /
   `xcodebuild` archive steps, run `security find-identity -v -p codesigning`
   and `security set-keychain-settings -t 3600 -u "$KEYCHAIN_PATH"` so a
   locked keychain cannot abort a long notarization/archive build
   (`docs/SIGNING.md` owns the CI Developer ID identity; do not hardcode
   `gnostr`'s development cert SHA or team ID).

If a macOS GUI/helper app is added later (`AppWithTool` pattern), keep the
privileged/network daemon boundary behind the existing loopback-only HTTP
API rather than embedding a writable node inside a privileged helper.

## 7. Standing constraints

- No new runtime dependencies in `libipfs.a` for Swift's benefit — Swift
  wraps the existing `ipfs_ffi_*` contract (`include/ipfs/ffi/ffi.h`).
- Every new binary artifact joins the release's `.sha256` + cosign +
  Nostr announce pipeline automatically.
- Any deliberate accommodation for Apple/Swift toolchain quirks is
  registered in `docs/INTEROP.md` in the same commit.
- Protocol correctness in C always takes priority over binding polish.
