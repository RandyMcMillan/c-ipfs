# Embedding c-ipfs (libipfs.a)

`make libipfs.a` produces a single fat static archive — every c-ipfs module,
the c-libp2p v2 stack, and the companion static archives (libp2p, multiaddr,
multihash, libwebsockets, libnostr, lmdb, secp256k1) merged into one
linkable `libipfs.a`. This is the gnostr-pool swap artifact (#49 phase 6):
it replaces the kubo Go FFI archive (`libkubo_ffi.a`) in their `build.rs`.

## Prebuilt release asset

Every release tag publishes `libipfs_<version>_<os>_<arch>.tar.gz`
alongside the binary tarballs: `lib/libipfs.a`, the public `include/`
tree, this document, LICENSE, and README — no source build needed. The
release workflow hard-gates the artifact before upload: it extracts the
tarball, compiles a minimal consumer (`ipfs_ffi_version`) against the
shipped headers, links with the line below, and runs it.

The archive is not (and cannot be) Apple-signed — a static archive is not
a linked Mach-O, so there is nothing for codesign/notarytool to attach to.
Integrity is the published `.sha256`; the signature story happens at your
link step, when your own Developer ID signs the binary the archive is
linked into. See `docs/SIGNING.md` §"What is NOT signed: libipfs.a".

## Link line

```
cc app.o libipfs.a -lpthread -lresolv -lm -lcurl -lz -lssl -lcrypto -lstdc++ -o app
```

On macOS:

```
cc app.o libipfs.a -lpthread -lresolv -lm -lcurl -lz -lssl -lcrypto -lc++ -framework SystemConfiguration -framework CoreFoundation -o app
```

Two build flavors exist, and the line above covers both:

- **BoringSSL flavor** (`HAS_LSQUIC=true` — the CI/release default): the
  BoringSSL archives are merged INTO `libipfs.a`, because tls.c/noise.c use
  BoringSSL-only symbols (`CBB_*`, `EVP_AEAD_*`) that system OpenSSL does
  not export. `-lstdc++`/`-lc++` is required (BoringSSL is C++);
  `-lssl -lcrypto` resolve nothing and are harmless.
- **OpenSSL flavor** (no boringssl build dir): tls.c compiles against
  system OpenSSL and `-lssl -lcrypto` are load-bearing. On macOS point at
  Homebrew's (`-L$(brew --prefix openssl@3)/lib`).

## Symbol naming

The FFI surface is `ipfs_ffi_*` (`include/ipfs/ffi/ffi.h`). Consumers coming
from the kubo FFI fork (`kubo_*` names) map mechanically —
`kubo_node_start` → `ipfs_ffi_node_start`, `kubo_pubsub_publish` →
`ipfs_ffi_pubsub_publish`, `kubo_get_logs` → `ipfs_ffi_get_logs`, etc. The
phase-6 differential harness (`test/scripts/test_pool_differential.sh`)
generates that mapping from the pool's `src/lib.rs` binding list and runs
the same behavior sequence against both archives.

## Notes for embedders

- One process can host N nodes (`ipfs_ffi_node_start` per repo); the pubsub
  mesh, seen-cache, strike/ban, and session registries are all node-scoped.
- `ipfs_ffi_node_start_api` binds loopback only unless
  `IPFS_FFI_ALLOW_NON_LOOPBACK_API=1` (the CoreAPI is writable — see
  `docs/INTEROP.md` shim 4).
- `IPFS_RPC_PORT` governs the daemon's legacy RPC listener only; FFI nodes
  use `ipfs_ffi_node_start_api` (ephemeral `tcp/0` supported).
- `ipfs_ffi_get_logs()` drains the process-global v2 log ring — call it on a
  timer if you want a log file (there is no per-node stdout).

## Consumer integration notes (from real embedders)

Lessons from projects embedding the crate in anger (gnostr-pool,
gnostr-mcp-agent). See `docs/ARCHITECTURE_HYBRID.md` for the full
C/FFI ↔ WASM capability and limit matrix.

- **Rust crates:** both `cipfs-sys` (raw FFI) and `cipfs` (safe wrapper)
  are published on crates.io and track the release version (`cargo add
  cipfs`, or `cargo binstall cipfs` for the CLI/TUI/git-remote binaries).
- **C library stdout pollution**: protocol INFO logs (noise, pubsub) print
  to stdout through buffered C stdio. For a CLI whose stdout must stay
  machine-readable, either redirect early (scoped `dup2` + `fflush` around
  init) or bind `libp2p_v2_logger_set_stream` and point it at /dev/null.
- **Same-host node port collisions**: repos initialized with the default
  tcp/4001 collide — the swarm sets SO_REUSEPORT, so a stale daemon can
  *answer another node's dials* (nondeterministic, maddening). Use
  `ipfs_ffi_init_repo_with_config` with `/ip4/127.0.0.1/tcp/0` (supported
  since v0.4.17) and read the bound port from `ipfs_ffi_node_api_addrs` /
  `ipfs_ffi_node_listening_addrs`.
- **Nostr + pubsub bindings:** relay publish/query, NIP-04/NIP-44
  encrypt/decrypt, NIP-59 gift-wrap, and gossipsub `peers`/`ls` are all
  exposed in `include/ipfs/ffi/ffi.h` and wrapped by `cipfs`. Request any
  additional bindings through the bindings-check gate — do NOT hand-declare
  symbols in downstream crates.
- **Multipart and NDJSON HTTP consumers:** `/api/v0/pubsub/pub` accepts
  raw request bodies as well as multipart; `/api/v0/pubsub/sub` emits
  strict NDJSON with no bare-newline keepalives (fixed in v0.4.23).
