# cipfs-sys

Raw FFI bindings to `libipfs.a` — the merged embed archive of
[c-ipfs](https://github.com/RandyMcMillan/c-ipfs). The build script locates
(or downloads + sha256-verifies) the archive, detects the TLS flavor
(OpenSSL vs merged BoringSSL), emits a glibc `__isoc23` compatibility shim
where needed, and links. Prefer the safe `cipfs` wrapper crate unless you
are writing one.
