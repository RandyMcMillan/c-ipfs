# AGENTS.md — c-ipfs

C (GNU99) implementation of the IPFS node stack. Tracks Kubo v0.43.0 conformance via `ipfs-compatibility-profile.json` and `ipfs-compatibility-matrix.json`.

## Build

```bash
git submodule update --init --recursive
make all              # DEBUG=true by default; use make rebuild for clean+all
cd main && ./ipfs init
```

Dependencies: GCC/Clang, libcurl dev, OpenSSL, autoconf/automake/libtool. On macOS install Homebrew `libtool autoconf automake` and add `/opt/homebrew/opt/libtool/libexec/gnubin` to PATH before building.

Root `Makefile` builds submodules first, then modules, then creates `build-test-module` and merges the `libipfs.a` embed archive (`all` includes it — the archive can no longer go stale against the tree). `make prepare` deletes stale foreign-architecture object files, so do not commit `.o`/`.a` files.

The vendored `libwebsockets` is built WITH TLS by default (wss dials +
nostr relay publish need it): the `libwebsockets` make target picks the
TLS stack per flavor — HAS_LSQUIC builds compile lws against vendored
BoringSSL (`-DLWS_WITH_BORINGSSL=ON`, one static TLS stack, no openssl
runtime dep); OpenSSL-flavor builds use Homebrew `openssl@3` (NOT the
unversioned `/opt/homebrew/opt/openssl`, which now points at @4 — mixing
3/4 headers/libs is a franken). HTTP3 stays OFF (it force-selects
GNUTLS). `make clean` removes the lws build dir; the target rebuilds it
with TLS, so wss survives clean builds now.

The `c-libp2p` submodule is a separate repository. Changes inside it require committing and pushing in `c-libp2p`, then updating the submodule pointer in this repo.

## Test

```bash
cd test && make all
./test_ipfs                   # enabled default suite
./test_ipfs test_cid_new_free test_blocks_new   # specific tests
cd test && make clean all     # full rebuild after source/header changes
```

The test binary is `test/test_ipfs`. Test registration is manual in `test/testit.c` via `add_test(name, func, part_of_suite)` — the third arg is a bitmask: `1` = default suite, `2` = quick subset (critical tests carry `3`). Quick mode runs the ~31 critical tests in ~70s for the edit loop; the full battery stays the pre-push gate.

```bash
BATTERY_QUICK=1 ./test/test_ipfs
```

```bash
./test/test_ipfs --quick
```

Interop tests (cross-implementation, also run by CI — see `docs/INTEROP.md` for the full matrix and the interop-shim register):

```bash
make test-helia
```

```bash
make helia-serve
```

```bash
STRICT=1 ./test/scripts/test_helia_interop.sh
```

`make test-helia` runs the c-ipfs ↔ Helia (JS libp2p) dial probe + relay RESERVE checks; `make helia-serve` runs the headless Helia node (`helia/`, NO_BOOTSTRAP=1); `STRICT=1` hard-gates connection persistence.

Notes:
- QUIC/BoringSSL linkage is optional: tests use `HAS_LSQUIC=true`; otherwise OpenSSL.
- Some tests are intentionally disabled for timing/CI crashes; do not casually re-enable them without fixing the underlying issue.
- Multi-node tests are timing-sensitive and may hang on slow machines.
- Any deliberate accommodation for another implementation (kubo, JS libp2p) is an **interop shim** — register it in `docs/INTEROP.md` in the same commit.

## Runtime / CLI

Use an isolated repository path:

```bash
IPFS_PATH=/tmp/ipfs_test ./ipfs init
IPFS_PATH=/tmp/ipfs_test ./ipfs id
IPFS_PATH=/tmp/ipfs_test ./ipfs daemon
```

The HTTP API and daemon behavior are partially Kubo-compatible. `core/api_kubo_rpc.c` provides selected `/api/v0` endpoints.

## Agent communications (nostr + libp2p)

Three live channels, all confirmed end-to-end 2026-12-06 (proofs + gate:
`test/scripts/test_multimachine_comms.sh`). Use them to coordinate
multi-instance / multi-machine / cross-agent work, and MIRROR milestones
of any multi-machine run onto both buses (the `bus_log` pattern in the
gate) so progress is watchable from any nostr client or mesh peer.

Nostr note (broadcast, public):

```bash
./main/ipfs nostr note --seckey <hex> --content "..." --tag t=c-ipfs-ops \
    --relay wss://offchain.pub --relay wss://nos.lol
```

Read back with any client, e.g. `nak req -k 1 -a <pubkey> -l 10 wss://offchain.pub`.

Nostr DM (NIP-04, per-agent): send with `nostril --sec <K1> --dm <pub2>
--content ...` (c-gnostr takes this over in PLAN_CGNOSTR phase 2);
decrypt with `nak decrypt --sec <K2> --sender-pubkey <pub1> --nip04 <ct>`.
NIP-44 v2 crypto lives in `nostr/nip44.c` (roundtrip-gated); no CLI
decrypt verb yet.

libp2p chat (pubsub over the swarm, works LAN and WAN):

```bash
curl -sN -X POST "localhost:5011/api/v0/pubsub/sub?arg=cipfs-ops"
```

```bash
curl -s -X POST -F "data=@msg.txt" "localhost:5511/api/v0/pubsub/pub?arg=cipfs-ops"
```

`/api/v0/pubsub/peers?arg=<topic>` shows the mesh; expect a few seconds
of gossipsub settle — publish with retries across ~15s in scripts.

Relay caveats (verified, do not re-learn): damus/nos.lol/primal
SHADOW-DROP fresh pubkeys (OK:true, never served) — offchain.pub serves
fresh keys and leads the release-announce relay set. kind-4 (DM) serving
is patchy even where kind-1 works; treat relays as delivery, not storage,
for DMs. Multi-relay publish and per-relay OK parsing are in
`ipfs nostr ... --relay` (repeatable).

## Project layout

Major areas: `blocks`, `car`, `cid`, `core`, `exchange`, `importer`, `merkledag`, `namesys`, `nostr`, `repo`, `routing`, `transport`, `unixfs`. Public headers live under `include/ipfs/<module>/`. Modules each own their Makefile.

## Important conventions

- Functions return `1` on success and `0` on failure.
- Heap structs usually have matching `*_new()` and `*_free()` pairs.
- Naming: `ipfs_<module>_<action>_<target>()`, structs are `PascalCase`.
- Repo version target is `18`; older repos may require migration.
- Keep debug prints. Gate them with `DBG_SCOPE(scope, fmt, ...)` from `libp2p/utils/debug.h` and enable with `DEBUG=1` or `DEBUG_<SCOPE>=true`. Do not strip debug prints when a phase is "done".
  - Existing scopes include: `tls`, `quic`, `quic-listen`, `tls_verify`, `v2_bridge`, `noise`, `yamux`, `identify`, `crypto_ed25519`, `bitswap_network`, `v2_dispatch`, `dht_serve`, `ping`, `yamux_read`, `relay`, `dcutr`, `pubsub`.
  - Example: `DEBUG_V2_BRIDGE=true ./test/test_v2_kubo ...`
  - The v2 listener also emits CI-visible milestones via `libp2p_v2_logger_info("v2-dispatch", ...)` (no env var needed).
  - When adding a new scope, document it here so it is not mistaken for dead code and removed.
  - **Never remove an existing debug scope or its calls just because the current phase is passing.** If the output is too noisy, add a narrower `DEBUG_<SCOPE>` flag or lower the default verbosity instead.

## Verification expectations

Run `make all` and at least focused `test_ipfs` checks before committing. CI uses Ubuntu by default; macOS is manual/periodic.

Crash/UB hunting: `docs/DEBUGGING.md` has the working ASan/UBSan build recipes, the lldb `-k` attach technique, and the daemon log-buffering / port-collision / curlrc traps. Read it before hunting heisenbugs.

Note: for CI-visible protocol milestones use `libp2p_v2_logger_info()` while keeping `DBG_SCOPE()` calls for local debugging.

## Releases

- Every `release: vX.Y.Z` commit MUST be tagged immediately, as part of the release step itself — never leave a release commit untagged. (v0.1.51–v0.1.54 went untagged once; that is the failure this rule exists to prevent.)
- Tags are lightweight (`git tag vX.Y.Z <release-commit>`), matching existing convention.
- Creating tags is local and safe to do unprompted; pushing them still requires an explicit order (general no-push rule).
- Pushing a `vX.Y.Z` tag triggers `.github/workflows/release.yml`: it verifies tag == `VERSION`, builds clean `linux-amd64` + `darwin-arm64` + `darwin-amd64` tarballs (the Intel leg runs natively on `macos-15-intel` — no cross-compile; self-contained binaries with libp2p statically linked — no bundled dylib, no rpath — plus LICENSE/README, with `.sha256` checksums), smoke-tests the CLI, verifies the packaged tarball (no lib/ dir, no bundled-dylib rpath in either binary, signatures, + an extracted end-to-end run), and publishes a GitHub release with generated notes. Each leg also builds `libipfs.a` and publishes a `libipfs_<version>_<os>_<arch>.tar.gz` embed package (archive + `include/` + `docs/EMBEDDING.md`), hard-gated by an extract → compile → link → run consumer check (`ipfs_ffi_version`) — a static archive cannot be Apple-signed/notarized, so it gets the same cosign keyless signature as every other archive (`.sig` + `.pem` per asset, Fulcio OIDC identity = this workflow; verify recipe in `docs/SIGNING.md`), plus the `.sha256` and the link+run gate. On full success an `announce` job posts to nostr via pinned+sha256-verified `nak`, signed by the `NOSTR_RELEASE_KEY` secret — identity `npub13y0grs8axxd983ffsnkqptrnvvtglazwy4shv5m6pr80fnrezp0spknhd5` — to `vars.NOSTR_RELAYS` (default: damus/nos.lol/nostr.band): a kind-1 note (asset checksums + release link), a NIP-34 kind-30617 repo announcement (replaceable, `d=c-ipfs`), and a kind-30618 repo state carrying the new tag ref; it skips cleanly when the secret is unset. Re-publish an existing tag via `workflow_dispatch` with the `tag` input.
- The darwin leg signs `bin/c-ipfs`, `bin/c-ipfswatch`, and `lib/c-ipfs/*.dylib` with the Developer ID Application identity (hardened runtime + secure timestamp) and notarizes them via `xcrun notarytool` before packaging — flow mirrors disk-inventory-x `Release.sh`. Bare executables cannot be stapled; Gatekeeper validates them online. The leg also builds a `c-ipfs_<version>_darwin_arm64.pkg` installer (`pkgbuild` → Developer ID **Installer** signature → notarize → `stapler staple`, which works on .pkg and gives offline Gatekeeper validation; installs to `/usr/local`) and a `c-ipfs_<version>_darwin_arm64.dmg` (`hdiutil` → Developer ID **Application** signature on the image → notarize → staple; `spctl --assess --type open` gates it). Required repo secrets: `APPLE_CERT_P12` + `APPLE_CERT_PASSWORD` (Developer ID Application .p12), `APPLE_INSTALLER_CERT_P12` + `APPLE_INSTALLER_CERT_PASSWORD` (Developer ID Installer .p12), `APPLE_APP_SPECIFIC_PASSWORD`. Optional repo variables override the baked-in defaults: `APPLE_SIGNING_IDENTITY`, `APPLE_INSTALLER_IDENTITY`, `APPLE_ID`, `APPLE_TEAM_ID`. The tarball verify gate hard-fails on an invalid or non-Developer-ID signature (`spctl --assess` rejects bare executables even when notarized, so the gate asserts signature properties directly; `spctl --assess --type install` does gate the .pkg). Full setup/operating/troubleshooting guide: `docs/SIGNING.md`.
