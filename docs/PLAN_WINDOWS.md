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

## Probe wall log (one entry per probe cycle; newest last)

- Wall #10 (cycle 11): LMDB — `mdb.c` calls
  `pthread_mutexattr_setrobust`/`pthread_mutex_consistent` under
  `MDB_USE_ROBUST` (default on), which MSYS2/cygwin headers do not
  declare. LMDB's documented escape hatch is `-DMDB_USE_ROBUST=0`;
  applied only on `MSYS*|CYGWIN*` in the root Makefile (other platforms
  keep crash-safe robust lock tables). With this, c-libp2p AND lmdb
  build; next walls expected in secp256k1 / c-libnostr / c-ipfs modules.
- Wall #9 (cycle 10): c-libp2p's own test build died in
  `thirdparty/mbedtls` — `libmbedx509.so.0` cannot find `-lmbedcrypto`
  under MSYS2. Root cause: the parent exports `SHARED=true` (for
  c-libp2p's dylib) and the vendored mbedtls Makefile inherited it
  (`all: shared static`) — but no consumer links the mbedtls shared
  artifacts at all (c-ipfs/libp2p.a link the .o directly). Fix:
  `make -C mbedtls all SHARED=` in thirdparty/Makefile. With this,
  c-libp2p compiles completely under MSYS2; the wall moves to later
  modules.
- Wall #8 (cycle 9): `net/socket.c` — `SO_REUSEPORT` undeclared under
  MSYS2 (BSD/Linux-ism; cygwin headers lack it). Guarded with
  `#if defined(SO_REUSEPORT)` in c-libp2p (SO_REUSEADDR already covers
  rebinding there). With this, the whole `net/` directory compiles under
  MSYS2; next walls expected in later modules.
- Wall #7 (cycle 8): c-libp2p link failed — undefined
  `libp2p_stream_new`/`libp2p_protocol_handler_new`/et al. Root cause was
  upstream one directory: `net/sctp.c` uses `IPPROTO_SCTP`, which MSYS2
  headers do not define, and the compile error halted the whole `net/`
  build (make stops at sctp.o; protocol.o/stream.o/etc. never compiled).
  Fixed in c-libp2p: guard the body with `#if defined(IPPROTO_SCTP)` and
  stub `-1` (no in-tree callers).
- Wall #6 (cycle 7): lws built to 89/126 then `wol.c` failed —
  `ETHER_ADDR_LEN` undeclared. MSYS2 is POSIX-compat (not `_WIN32`) and
  its headers don't define it. Fork fix: default `ETHER_ADDR_LEN` to 6 in
  `include/libwebsockets.h` when the platform blocks leave it undefined.
  With walls #4/#5 in place this was the last lws wall: lws now builds
  completely under MSYS2.
- Wall #5 (cycle 6): all OpenSSL symbol probes read "absent"
  (`RSA_set0_key`, `X509_VERIFY_PARAM_set1_host`, …) so lws-genrsa.c took
  its OpenSSL-1.0-era code path and failed on OpenSSL 3.x's opaque `RSA`.
  Root cause was not the probes themselves (fork fix in wall #4 holds) but
  the input: the Makefile's `cc -print-file-name=libssl.so` resolves to
  ghost paths under the repo root on MSYS2, so lws linked probe programs
  against nonexistent files. Fix: detect `MSYS*|CYGWIN*` and use
  `/usr/lib/libssl.dll.a;/usr/lib/libcrypto.dll.a` (the real MSYS2 import
  libs) instead.
- Wall #4 (cycle 5): `LWS_HAVE_RSA_SET0_KEY` etc. read absent even with
  correct paths — `CHECK_FUNCTION_EXISTS` links a probe program, and
  `CMAKE_REQUIRED_LIBRARIES` lacked the OpenSSL libs on the
  `PC_OPENSSL_FOUND` path. Fork fix: add `${OPENSSL_LIBRARIES}` to
  `CMAKE_REQUIRED_LIBRARIES` before the symbol probes.
- Wall #3 (cycles 3–4): `LWS_WITH_GENCRYPTO=OFF` is a dead end —
  `tls.c:869` calls `lws_genhash_*` unconditionally, so GENCRYPTO must
  stay ON and the 1.0-era genrsa code must compile (fixed via walls #4/#5).
- Wall #2 (cycle 2): `EVP_MD_CTX` macro ping-pong under MSYS2 headers.
- Wall #1 (cycle 1): `net/route.h` missing under MSYS2 (fork-patched in
  lws; plat/unix guards).

## Decision log

- 2026-12-06: probe-first approach chosen over a blind `windows-latest`
  matrix entry (a red leg on every tag is noise; the probe answers the
  feasibility question with evidence).
