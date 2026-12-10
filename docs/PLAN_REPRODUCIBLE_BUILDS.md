# PLAN_REPRODUCIBLE_BUILDS — Guix packaging + deterministic C & Rust builds

**Directive (designer, 2026-12-10):** research Guix build tooling for the C
stack and deterministic Rust builds; reference gist
`f8ff213c05ba69895bf39039b834f82b` (zero-dependency SHA-256, Nix/Guix
base32, XOR-compressed 20-byte hash, two-stage fixed-output store-path
derivation).

## Current state (audited 2026-12-10)

- `main/Makefile` already honors `SOURCE_DATE_EPOCH` for `C_IPFS_BUILD_DATE`
  (falls back to `date -u`), and stamps `C_IPFS_COMMIT` from `git rev-parse`.
- Release CI (`.github/workflows/release.yml`) runs `make clean all` and
  `cargo build --release --locked` **without** exporting `SOURCE_DATE_EPOCH`,
  `TZ=UTC`, `LC_ALL=C`, path-remapping flags, or deterministic `ar`/linker
  flags — so two builds of the same tag are not yet byte-identical.
- `cipfs` / `cipfs-sys` have zero external runtime dependencies
  (`--no-default-features`), and the C side vendors all libraries as git
  submodules (boringssl, lsquic, libwebsockets, lmdb, secp256k1, c-libp2p,
  c-libnostr, c-multicodec, c-ipld).
- `guix` is not installed on BPro (macOS); Linux containers / the `syd1`
  droplet can run Guix without touching the host.

## 1. Deterministic C builds (`make reproducible`)

Add a `reproducible` target (or `REPRODUCIBLE=1` on `all`) that exports:

```make
export SOURCE_DATE_EPOCH ?= $(shell git log -1 --pretty=%ct 2>/dev/null || echo 0)
export TZ := UTC
export LC_ALL := C
export ZERO_AR_DATE := 1
REPRO_CFLAGS := -ffile-prefix-map=$(CURDIR)=. -fdebug-prefix-map=$(CURDIR)=. -Wno-date-time
REPRO_LDFLAGS := $(if $(filter Darwin,$(shell uname -s)),-Wl,-no_uuid,-Wl,--build-id=none)
```

Audit items to verify with `diffoscope` / `sha256sum` across two clean
Docker builds (`docker/Dockerfile.cross`):
- `__DATE__` / `__TIME__` / `__FILE__` in vendored submodules (`-Wno-date-time`
  turns `__DATE__`/`__TIME__` into errors so any use fails loudly).
- `ar` member timestamps (`ZERO_AR_DATE=1` for Darwin `/usr/bin/libtool -static`
  and `libtool`; GNU `ar` defaults to deterministic `D` mode).
- CMake submodules (`boringssl`, `lsquic`, `libwebsockets`, `c-libnostr`):
  pass `-DCMAKE_BUILD_TYPE=Release` + `-ffile-prefix-map` so debug paths and
  RPATHs don't embed the checkout directory.
- `libipfs.a` member ordering: `Makefile`'s `LIBIPFS_OBJS` uses explicit
  lists + sorted wildcards; pin wildcard order (`$(sort $(wildcard ...))`)
  so filesystem readdir order cannot reorder archive members.
- macOS Apple-notarized `.pkg`/`.dmg` contain signing timestamps by design;
  reproducibility applies to the unsigned `c-ipfs` / `libipfs.a` payloads
  before `codesign`.

**Gate:** `.github/workflows/reproducible.yml` builds `linux/amd64` twice in
fresh containers with the same `SOURCE_DATE_EPOCH` and fails if
`main/ipfs` or `libipfs.a` SHA-256 differs.

## 2. Guix package for the C stack (`guix/c-ipfs.scm`)

- Add `guix/c-ipfs.scm` using `gnu-build-system`:
  - Each submodule is a fixed-output `origin` (sha256 in `nix-base32`),
    unpacked into the source tree before `make all` (matching
    `.gitmodules` paths so existing `Makefile` rules work unchanged).
  - Native inputs: `gcc`, `gnu-make`, `cmake`, `autoconf`, `automake`,
    `libtool`, `perl`, `python`, `pkg-config`.
  - Library inputs (system equivalents where ABI-compatible, vendored where
    pinned): `curl`, `openssl` / `zlib`; vendored `boringssl` + `lsquic`
    keep the single-TLS-stack invariant (AGENTS.md).
  - Arguments: `#:make-flags` with `SOURCE_DATE_EPOCH`, `HAS_LSQUIC=true`,
    `DESTDIR`/`PREFIX` install into `$out`; `strip` phase keeps `libipfs.a`
    separate (`$out/lib/libipfs.a`).
- Make targets (run Guix in Docker on macOS, natively on Linux):
  - `make guix-hash` — print `nix-base32` hashes of the pinned submodules.
  - `make guix-build` — `guix build -f guix/c-ipfs.scm` (via Docker when
    `guix` is not on `PATH`).
  - `make guix-check` — `guix build --check --rounds=2 -f guix/c-ipfs.scm`.

## 3. Deterministic Rust builds + zero-dependency Guix store paths

### Deterministic Rust flags (`Cargo.mk`)

Add `build-reproducible`:

```make
export SOURCE_DATE_EPOCH ?= $(shell git log -1 --pretty=%ct 2>/dev/null || echo 0)
export CARGO_INCREMENTAL := 0
export RUSTFLAGS := --remap-path-prefix=$(REPO_ROOT)=/src \
	-C link-arg=$(if $(filter Darwin,$(shell uname -s)),-Wl,-no_uuid,-Wl,--build-id=none)
build-reproducible:
	$(CARGO) build --manifest-path $(CARGO_MANIFEST) --release --locked
```

(`Cargo.lock` is already committed and `--locked` is already enforced; no
build script embeds wall-clock time — `cipfs-sys/build.rs` only compiles
`libipfs.a` and emits link search paths.)

### Zero-dependency Guix hash tool from the designer's gist

Adopt the gist's `std`-only primitives (SHA-256, Nix base32 alphabet
`0123456789abcdfghijklmnpqrsvwxyz`, 20-byte XOR `compress_hash`,
`compute_fixed_output_store_path`) as a small CLI/bin target (e.g.
`rust/cipfs/src/bin/cipfs-guix-hash.rs` or `scripts/guix_store_path.rs`)
**with no new crate dependencies**, keeping the gist's golden vectors as
unit tests:
- SHA-256(`""`) = `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855`
- SHA-256(`"abc"`) = `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`
- Sample compressed base32 = `643dmxwp8ips5hvhm3w4zj960knc4cz3`
- `hello-2.10.tar.gz` store path =
  `/gnu/store/hbdalsf5lpf01x4dcknwx6xbn6n5km6k-hello-2.10.tar.gz`

Use it to:
1. Compute/verify `nix-base32` submodule hashes for `guix/c-ipfs.scm`.
2. Emit a release manifest mapping each release tarball's SHA-256 to its
   deterministic Guix fixed-output store path, publishable alongside the
   release (and announced as a Nostr kind-1064/39078 manifest).
3. Cross-check against `guix hash -f nix-base32 <file>` in CI.

## Suggested landing order

1. `build-reproducible` + `REPRODUCIBLE=1` flags + two-build SHA-256 CI gate.
2. Zero-dependency Guix hash bin + golden-vector tests.
3. `guix/c-ipfs.scm` + `make guix-build` / `guix-check` (Dockerized Guix).
4. Attach the Guix store-path manifest to `release.yml` (optional phase).
