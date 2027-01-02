# AGENTS.md — c-ipfs

C (GNU99) implementation of the IPFS node stack. Tracks Kubo v0.43.0 conformance via `ipfs-compatibility-profile.json` and `ipfs-compatibility-matrix.json`.

## Build

```bash
git submodule update --init --recursive
make all              # DEBUG=true by default; use make rebuild for clean+all
cd main && ./ipfs init
```

Dependencies: GCC/Clang, libcurl dev, OpenSSL, autoconf/automake/libtool. On macOS install Homebrew `libtool autoconf automake` and add `/opt/homebrew/opt/libtool/libexec/gnubin` to PATH before building.

Fresh macOS checkouts need cmake >= 4.4.5: cmake 4.4.4 deterministically fails the lsquic configure with `configure_package_config_file ... No such file or directory` (CMakeFiles output-dir creation regression, fixed in 4.4.5). Also never run `make all` while a Homebrew cmake upgrade is in flight — module files flicker mid-relink and produce the same ENOENT transiently; wait for `brew` to exit.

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

Local WASM playground (`docs/wasm/`, builds via `emcc` or Docker and opens `http://127.0.0.1:8088/`):

```bash
make wasm-serve
```

`make test-helia` runs the c-ipfs ↔ Helia (JS libp2p) dial probe + relay RESERVE checks; `make helia-serve` runs the headless Helia node (`helia/`, NO_BOOTSTRAP=1); `STRICT=1` hard-gates connection persistence.

Cross-version interop — previous published release vs the current tree, hermetic two-node:

```bash
make cross-version
```

`make cross-version` downloads the previous release's published binary (default `CROSS_VERSION_PREV=0.6.7`, cached + checksum-verified under `.cross-version-cache/`), runs it as a separate node against the current build, and hard-gates swarm connect, cross-version bitswap (byte-exact), pubsub both directions, DHT surface compatibility (including the bare `/api/v0/dht?provide=` form), and a nostr bus matrix over both nodes' built-in relays (kind-1 publish/read-back both directions, NIP-04 DM decrypt, negentropy NEG-OPEN framing each way) — catching protocol self-drift a same-build battery cannot see. Two daemons by design: two `libipfs.a` archives can never share one process (identical symbols, linker interposition).

Fractal binary over a real nostr relay — broadcast, reconstruct, bit-verify, execute:

```bash
make fractal-nostr
```

`make fractal-nostr` packetizes a real built binary (`main/c-gnostr`), publishes the kind-39078 manifest + kind-39079 base64 slices to a real relay (default syd1, `NOSTR_RELAY` override), fetches them back in a fresh repo purely from the relay — Schnorr-verifying every event, intentionally omitting one leaf to force XOR repair — reconstructs the binary bit-exact (sha256), and executes it. Network + reachable relay required (like mm-comms, not CI-hermetic).

Notes:
- QUIC/BoringSSL linkage is optional: tests use `HAS_LSQUIC=true`; otherwise OpenSSL.
- Upstream `jb55/nostril` (pinned via `NOSTRIL_UPSTREAM_PIN`, built by `test/scripts/nostril_upstream.sh`) is a deliberate CI-only **reference implementation** for the differential crypto gates (test_crypto_vectors, test_secp256k1_nostril, test_sha256_cross) — not a dependency (the in-tree submodule was removed; c-gnostr replaced it in the build). Keep it: c-gnostr is a circular oracle against c-ipfs (same vendored secp256k1); nostril is an independent caller of the curve. Dogfood c-gnostr everywhere else.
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

Read back with our own client (dogfood — one event JSON per line on
stdout, per-relay counts on stderr):

```bash
./main/ipfs nostr req --author <pubkey> --kind 1 --limit 10 --relay wss://offchain.pub
```

Do NOT reach for `nak`: the v0.22.3 nodb darwin-arm64 binary connects but
returns ZERO events for every query (even firehose) — a broken reader that
nearly got a healthy relay blamed for shadow-dropping (2026-12-07). Our own
syd1 relay (`ws://209.38.92.146:7777`) serves REQ and negentropy
(`NEG-OPEN`/`NEG-MSG`; filtered-frame bug fixed in `53ce7aa`) — verified
over WAN (2026-12-10):

```bash
./main/ipfs nostr negsync --relay ws://209.38.92.146:7777
```

Nostr DM (NIP-04 kind 4, NIP-44 kind 44, NIP-59 gift wrap 1059, per-agent).
NIP-04/NIP-44 crypto lives in `nostr/nip04.c` / `nostr/nip44.c`; no
`nak`/`nostril` needed:

```bash
./main/ipfs nostr dm send --to <hex pubkey> --text "..." --relay <url>
```

```bash
./main/ipfs nostr dm recv --relay <url>
```

```bash
cipfs nostr dm recv --seckey <hex> --relay <url>
```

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

### Crawler, ASMap, and multi-machine make targets

Relay crawler (default merges 57 embedded seeds + `<repo>/nostr/relays.yaml`
+ `--seeder` sources + online lists + prior LMDB catalog; `--discover`
streams r-tags on `--max-active-relays`, default 50). Repeatable `--seeder`
accepts a local `relays.yaml`/`relays.json`, an HTTP(S) URL, `/ipfs/<cid>` or
`/ipns/<id>` paths (via the running daemon API), or a `ws(s)://` relay
(queried for kinds 10002/30166/10166). `--export` writes `relays.json`,
`relays.yaml`, `index.html`, and `asmap.json`; `--publish` also IPNS-publishes
the root and signs + publishes a NIP-65 kind-10002 seed list to `--relay`:

```bash
make crawl CRAWL_ARGS='--offline --workers 16 --seeder ws://209.38.92.146:7777'
```

Relay ASMap (`<repo>/nostr/asmap.json` + Bitcoin Core binary `asmap.raw`;
clean-room C codec in `nostr/asmap.c`, byte-exact vs `asmap.py`):

```bash
make asmap ASMAP_ARGS='--prefix-map prefixes.csv --raw asmap.raw --lookup 1.2.3.4'
```

Multi-machine gates (BPro ↔ M1 `git@DeepSpaceM1.local` — mDNS survives DHCP
lease changes, WAN droplet `syd1`):

```bash
make mm-comms PIPE_DEBUG=1
```

```bash
make mm-git
```

```bash
make mm-watch MM_PEER_ADDR=/ip4/<m1-ip>/tcp/47401/p2p/<peer>
```

```bash
make mm-matrix
```

```bash
make mm-fractal
```

```bash
make mm-fractal-bin RELEASE_TAG=v0.6.0
```

```bash
make mm-fractal-car RELEASE_TAG=v0.6.0
```

```bash
make mm-bench-fractal
```

```bash
make test-watch-fractal
```

Note M1's `.bashrc` prints banner noise on non-interactive SSH and breaks
`scp` — stream files via ssh instead:

```bash
ssh git@DeepSpaceM1.local 'cat > /tmp/f' < local-file
```

## GitHub automation (gnostr-mcp-agent)

`gnostr-mcp-agent` (the `github_mcp_agent` repo's Rust CLI, installed from
source on both machines) drives the GitHub MCP server with natural
language. Use it for exploratory repo work (audit surveys, issue triage);
for precise queries `gh` is faster.

```bash
gnostr-mcp-agent --github-token "$(gh auth token)" search -r RandyMcMillan/c-ipfs -q "<natural language task>"
```

- Subcommands: `search repo issues prs actions code-security secret-protection security-advisories notifications labels` … each takes `-q`, `-r owner/repo` (default is `gnostr-org/gnostr` — always pass `-r`), and `--tools` to restrict/drive specific MCP tools deterministically.
- `gnostr-mcp-agent --list-tools` needs no token or LLM.
- LLM backend is REQUIRED for natural-language routing. The default (GitHub Models) needs a FINE-GRAINED PAT with `Models: Read` — a plain `gh auth token` FAILS with "requires a fine-grained PAT". Alternatives: `OPENAI_API_KEY`, or local Ollama via `--llm-url http://localhost:11434/v1` (not installed on DeepSpaceMBPro as of 2026-12-07).
- Planned role: findings surface for the multi-agent security audit (issues filed/triaged via MCP), feeding docs/SECURITY_AUDIT.md.

## Project layout

Major areas: `blocks`, `car`, `cid`, `core`, `exchange`, `importer`, `merkledag`, `namesys`, `nostr`, `repo`, `routing`, `transport`, `unixfs`. Public headers live under `include/ipfs/<module>/`. Modules each own their Makefile.

## Important conventions

- ALL TUI work is in the rust ratatui implementation (designer, 2026-12-09, permanent). The `cipfs-tui` binary + `rust/cipfs/src/tui/` is the only growth surface; it is TestBackend-covered. The C tuibox dashboard (`cmd/ipfs/tui.c`) is frozen, its `tui` CLI verb is disabled (code stays, unreachable), and it must not be revived or extended — bugfixes only.
- Functions return `1` on success and `0` on failure.
- Heap structs usually have matching `*_new()` and `*_free()` pairs.
- Naming: `ipfs_<module>_<action>_<target>()`, structs are `PascalCase`.
- **Contributor attribution (designer, 2026-12-31):** commits landed from a PR keep the original author's commit — always `git cherry-pick -x` (authorship + provenance trailer ride along), never hand-port someone else's change into your own commit. Fixes that must fold into a cherry-pick amend WITHOUT changing the author (`git commit --amend` preserves it). When a PR is superseded this way, its closing comment credits the author commit-by-commit. (The PR #24 landings are the reference example: `74e8614`, `cefe319`, `be0ba31`, `5eb6ce1` all carry Richard J. Safier's authorship; `7f6220d` is authored under his machine identity `ms <ms@dgx-00.xenon.fun.local>`.)
- **C# bindings are downstream scope (designer, 2027-01-02):** downstream C# FFI (rsafier's project) is a supported consumption pattern, but no C# code, projects, or CI ever enter this tree. This repo's obligation is the native contract — shared `libipfs` per platform, plain C ABI, per-thread errors — documented in `docs/EMBEDDING.md` §"C# / P/Invoke". C#-breaking ABI changes must be caught by the release embed gate, not by downstream bug reports.
- C formatting / linting: `.clang-format` (tabs width 8, `Type* p` pointer-left, K&R braces, `SortIncludes: Never` — header order is load-bearing, `ColumnLimit: 0`) and `.clang-tidy` (C-only bugprone / CERT-C / clang-analyzer checks; `WarningsAsErrors` empty while the legacy tree is triaged). Use `make format FILES='...'`, `make format-check FILES='...'`, and `make lint FILES='...'` on changed C files — never mass-reformat untouched modules or mix style-only churn into functional commits. Enable the pre-push ratchet with `make hooks` (`githooks/pre-push` checks C files changed vs `@{u}` and runs `scripts/clang_format_token_check.py` on C pushes; one-off bypass `SKIP_FORMAT_HOOK=1 git push ...`, or `SKIP_TOKEN_CHECK=1` to skip only the 8s token pass). Burn-down plan: `docs/PLAN_CLANG_FORMAT.md`. On macOS the tools ship in Homebrew LLVM (`/opt/homebrew/opt/llvm/bin`, auto-detected by the Makefile).
- Repo version target is `18`; older repos may require migration.
- Version bumps: `VERSION`, the rust workspace `Cargo.toml`, the
  `cipfs-sys` dep pin, `cipfs-sys/build.rs` (LIBIPFS_RELEASE), the TUI
  version strings, AND `rust/Cargo.lock` all ride the SAME commit —
  release.yml builds the tag with `--locked`, and a tag whose lock file
  predates the bump fails every build leg (v0.4.4 first-tag failure).
- **Status reports must always print protocol status.** Every status
  summary — end of session, release prep, standing check-ins — includes a
  Protocol section: what's verified working, what's known-broken (with
  the issue reference), and what protocol work is next. Protocol
  correctness outranks features; when in doubt, say the protocol state
  out loud even if nobody asked.
- Crypto design objective (binding): no new dependencies — primitives come from the in-tree stack (OpenSSL/BoringSSL EVP, vendored secp256k1); hand-rolled constructions are allowed only with published test vectors, and all new cryptography ships with those vectors (plus rust-crate oracles where specs are thin). See docs/PLAN_KEYS.md.
- Keep debug prints. Gate them with `DBG_SCOPE(scope, fmt, ...)` from `libp2p/utils/debug.h` and enable with `DEBUG=1` or `DEBUG_<SCOPE>=true`. Do not strip debug prints when a phase is "done".
  - Existing scopes include: `tls`, `quic`, `quic-listen`, `tls_verify`, `v2_bridge`, `v2_listen`, `noise`, `yamux`, `identify`, `crypto_ed25519`, `bitswap_network`, `v2_dispatch`, `dht_serve`, `ping`, `yamux_read`, `relay`, `dcutr`, `pubsub`, `crawl`, `ws-dial`, `nostr-relay`.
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
- Version bump lockstep surfaces (all in ONE commit): `VERSION`, `rust/Cargo.toml` (workspace), `rust/cipfs/Cargo.toml` (dep pin), `rust/cipfs-sys/build.rs` (`LIBIPFS_RELEASE` — the crates consumer download pin; it is `&str = "X.Y.Z"` format, NOT `version =`, and was missed by a sed pass once, shipping 0.4.6–0.4.8 crates that downloaded 0.4.5's archive), and `rust/Cargo.lock`.
- Tags are lightweight (`git tag vX.Y.Z <release-commit>`), matching existing convention.
- Creating tags is local and safe to do unprompted; pushing them still requires an explicit order (general no-push rule).
- **Incremental patch releases (designer, 2026-12-31):** every verified increment ships as a patch release as soon as it lands on master — the `release: vX.Y.Z` commit (lockstep surfaces above) tagged immediately, pushed, and confirmed by CI plus the MM/MR droplet gates before the next increment starts. Version numbers are cheap; VERSION drift on an unpushed master is forbidden (release.yml verifies tag == VERSION).
- **Release ritual when pushing (explicit order required):**
  1. **Submodule CI (`Act Submodules CI` / `.github/workflows/act-submodules.yml`):** for every submodule touched since the last release (`c-libp2p/c-multiaddr`, `c-libp2p`, …), run its own workflow locally with `make -C <submodule> act-build ACT_QUIET=true` (Docker + `act`; defaults to `linux/amd64` via `ACT.mk`). Never push a release while a changed submodule's `act-build` is red, and after pushing confirm the `Act Submodules CI` run on GitHub is green too.
  2. **Push submodules FIRST in dependency order** — `c-libp2p/c-multiaddr` → `c-libp2p` → `c-ipfs` (`master` + the `vX.Y.Z` tag). Pushing `c-ipfs` or a tag before its submodule commits exist on their remotes makes every `release.yml` and `Act Submodules CI` leg fail in `actions/checkout` (`not our ref ...`), leaving an empty GitHub release with zero assets (happened to `v0.4.17`–`v0.4.19`).
  3. **Verify the release assets:** watch `gh run list -R RandyMcMillan/c-ipfs` until `Release` completes and confirm `gh release view vX.Y.Z -R RandyMcMillan/c-ipfs --json assets` actually lists the tarballs.
  4. **Verify droplet convergence:** `ssh root@209.38.92.146 'readlink -f /opt/c-ipfs/current; systemctl is-active c-ipfs'` within one 15-minute cron cycle (or run `/root/deploy.sh` once — see `docs/INFRA.md`).
  5. **Check the repo's Nostr DMs:** `release.yml` sends a best-effort NIP-04 release receipt self-DM from `NOSTR_RELEASE_KEY` (`891e81c0fd319a53c52984ec00ac7363168ff44e256176537a08cef4cc79105f`) on success, and a `notify-failure` DM when a tag build fails. Confirm the receipt arrived (and check for any failure alerts) with:

  ```bash
  ./main/ipfs nostr dm recv --with 891e81c0fd319a53c52984ec00ac7363168ff44e256176537a08cef4cc79105f --limit 5 --relay wss://offchain.pub
  ```
  6. **Advance the `rust.yml` pins:** once `Release` has uploaded `vX.Y.Z` assets (and `publish-crates` has published `X.Y.Z` to crates.io), bump `CIPFS_PINNED` — and `CIPFS_BINSTALL_PINNED` after confirming `cargo search cipfs` shows `X.Y.Z` — in `.github/workflows/rust.yml` in their own `ci:` commit. `rust.yml` links the pinned release archive, so leaving the pin behind breaks new FFI tests (v0.4.23's `repo_paths` failed against 0.4.16's `mkdir`-only init) and hides the new `cipfs`/`cipfswatch`/`cgnostr` bins from `binstall-consumer-smoke`.
- Pushing a `vX.Y.Z` tag triggers `.github/workflows/release.yml`: it verifies tag == `VERSION`, then builds four legs — `ubuntu-latest` (glibc), `macos-latest`, `macos-15-intel` (native Intel, no cross-compile), and an `alpine:3.23` container leg (musl; Cargo ≥ 1.90 for `edition2024` lockfile entries; gcompat bootstrap before any JS action because the runner injects a glibc Node) — producing `c-ipfs_<version>_{linux,linux_musl,darwin}_{amd64,arm64}.tar.gz` with SIX binaries each (C: `c-ipfs`, `c-ipfswatch`, `c-gnostr`; Rust: `cipfs`, `cipfswatch`, `cgnostr`), self-contained (libp2p + BoringSSL statically linked), with `.sha256` checksums. The verify gate hard-fails on: bundled-dylib rpaths, invalid/non-Developer-ID signatures, and any rust bin dynamically linking the build host's OpenSSL (`otool`/`readelf` NEEDED check — the v0.3.4 shipped-broken-bins regression gate). Each leg also publishes a `libipfs_<version>_<os>_<arch>.tar.gz` embed package (archive + `include/` + `docs/EMBEDDING.md`) gated by an extract → compile → link → run consumer check, and every archive gets a cosign keyless signature (`.sig` + `.pem`; verify recipe in `docs/SIGNING.md`). A tag-gated `publish-crates` job then publishes `cipfs-sys` and `cipfs` to crates.io (workspace version tracks the release tag; `CARGO_REGISTRY_TOKEN` secret needs the `publish-new` scope for first publishes; `[package.metadata.binstall]` in `rust/cipfs/Cargo.toml` lets `cargo binstall cipfs` install the released binaries). On full success an `announce` job dogfoods the just-released linux binary to post to nostr, signed by the `NOSTR_RELEASE_KEY` secret — identity `npub13y0grs8axxd983ffsnkqptrnvvtglazwy4shv5m6pr80fnrezp0spknhd5` — to `vars.NOSTR_RELAYS` (default led by `wss://offchain.pub`: damus/nos.lol/primal shadow-drop fresh pubkeys): a kind-1 note (asset checksums + release link), a NIP-34 kind-30617 repo announcement (replaceable, `d=c-ipfs`), and a kind-30618 repo state carrying the new tag ref; it skips cleanly when the secret is unset. Re-publish an existing tag via `workflow_dispatch` with the `tag` input.
- The darwin legs sign all six `bin/` executables with the Developer ID Application identity (hardened runtime + secure timestamp) and notarize them via `xcrun notarytool` before packaging — flow mirrors disk-inventory-x `Release.sh`. Bare executables cannot be stapled; Gatekeeper validates them online. The leg also builds a `c-ipfs_<version>_darwin_<arch>.pkg` installer (`pkgbuild` → Developer ID **Installer** signature → notarize → `stapler staple`, which works on .pkg and gives offline Gatekeeper validation; installs to `/usr/local`) and a matching `.dmg` (`hdiutil` → Developer ID **Application** signature on the image → notarize → staple; `xcrun stapler validate` gates it — `spctl --assess --type open` rejects dmgs). Required repo secrets: `APPLE_CERT_P12` + `APPLE_CERT_PASSWORD` (Developer ID Application .p12), `APPLE_INSTALLER_CERT_P12` + `APPLE_INSTALLER_CERT_PASSWORD` (Developer ID Installer .p12), `APPLE_APP_SPECIFIC_PASSWORD`. Optional repo variables override the baked-in defaults: `APPLE_SIGNING_IDENTITY`, `APPLE_INSTALLER_IDENTITY`, `APPLE_ID`, `APPLE_TEAM_ID`. The tarball verify gate hard-fails on an invalid or non-Developer-ID signature (`spctl --assess` rejects bare executables even when notarized, so the gate asserts signature properties directly; `spctl --assess --type install` does gate the .pkg). Full setup/operating/troubleshooting guide: `docs/SIGNING.md`.
