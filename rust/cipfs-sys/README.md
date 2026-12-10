# cipfs-sys

Raw FFI bindings to `libipfs.a` — the merged embed archive of
[c-ipfs](https://github.com/RandyMcMillan/c-ipfs). The build script locates
(or downloads + sha256-verifies) the archive, detects the TLS flavor
(OpenSSL vs merged BoringSSL), emits a glibc `__isoc23` compatibility shim
where needed, and links. Prefer the safe `cipfs` wrapper crate unless you
are writing one.

Archive lookup order:

1. `CIPFS_LIB_DIR` (a directory containing `libipfs.a` or `lib/libipfs.a`).
2. `<repo-root>/libipfs.a` for in-tree builds (`make libipfs.a`).
3. Pinned release `libipfs_<ver>_<target>.tar.gz` from GitHub Releases
   (`darwin_arm64`, `darwin_amd64`, `linux_amd64`, `linux_arm64`), verified
   against its `.sha256` sidecar via `sha256sum` or `shasum`.
