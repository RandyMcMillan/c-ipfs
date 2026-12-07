# PLAN_WINDOWS.md — Windows in the release/publish matrix

Question (2026-12-06): can we add a Windows leg to `release.yml`?

**Short answer: not yet — a matrix leg is trivial YAML, but the C core is
POSIX-only. This is a port, not a matrix entry. Phase 0 (probe) is landed;
promote to the release matrix only after Phase 1 is green.**

## Portability surface (measured on master)

Third-party deps are fine — boringssl, secp256k1, lmdb, libwebsockets and
lsquic all ship upstream Windows support. The blocker is first-party code:

- 94 files include `<unistd.h>` (core, c-libp2p, transport, exchange, cmd).
- `pthread_*` used across core, exchange/bitswap, c-libp2p, routing, nostr.
- 57 files include POSIX socket headers (`sys/socket.h`, `netinet/*`,
  `arpa/inet.h`) — MinGW/Win32 has none of these (winsock2 only).
- `fork`/daemonization, `fcntl` repo locking, POSIX signals in `core/daemon.c`,
  `repo/fsrepo/lock.c`.
- Build system is POSIX make + shell; packaging uses `install_name_tool`
  (macOS) / `patchelf` (Linux); the test harness is shell scripts + `test_ipfs`.

## Phases

- **Phase 0 — probe (landed).** `.github/workflows/windows-probe.yml`:
  dispatch-only `windows-latest` job attempting `make all` under the MSYS2
  **MSYS** (cygwin-compat) toolchain, which provides unistd/sockets/pthreads
  as a compatibility layer. Uploads `build-log.txt` as an artifact. This
  tells us the real breakage list instead of guessing. Never blocks releases.

- **Phase 1 — MSYS-runtime build.** Fix what the probe surfaces (expected:
  missing `sys/un.h` bits, `install_name_tool`/`patchelf` steps need
  skipping on Windows, LMDB/secp256k1 config flags). Ship an
  **experimental** `c-ipfs_<ver>_windows_amd64-msys.zip` bundling
  `msys-2.0.dll` + dep DLLs. Rust bins follow once `libipfs.a` builds there
  (cipfs-sys links the archive); the crates.io publish is source-only and
  already OS-agnostic.

- **Phase 2 — native MINGW64 port (only if demand justifies).** Compat shim
  over winsock2 / winpthreads / dirent / getopt, no msys DLL dependency.
  Sized in weeks, not days. Not started.

- **Phase 3 — release matrix promotion.** Only after Phase 1 is green and
  stable: add the Windows leg to `release.yml`, decide on Authenticode
  signing (separate cert purchase — the Apple Developer ID does not cover
  Windows), and pick distribution (GitHub release asset first; scoop/winget
  later; the Homebrew formula stays macOS/Linux).

## Decision log

- 2026-12-06: probe-first approach chosen over a blind `windows-latest`
  matrix entry (a red leg on every tag is noise; the probe answers the
  feasibility question with evidence).
