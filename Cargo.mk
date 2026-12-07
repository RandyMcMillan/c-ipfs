# Cargo.mk — make tooling over cargo for the rust workspace.
# The repo is make-first; this gives the rust side the same entry points
# for humans, CI, and the release legs.
#
#   make -f Cargo.mk build                  # debug build (all bins; from root or rust/)
#   make -C rust -f Cargo.mk build-release  # release build (what ships)
#   make -C rust -f Cargo.mk test           # full suite vs repo-root libipfs.a
#   make -C rust -f Cargo.mk test-alignment # alignment suite only
#   make -C rust -f Cargo.mk bindings-check # header <-> bindings drift gate
#   make -C rust -f Cargo.mk clippy         # lints (warnings as errors)
#   make -C rust -f Cargo.mk fmt-check      # rustfmt gate
#   make -C rust -f Cargo.mk publish-dry-run# crates.io dry-run (both crates)
#   make -C rust -f Cargo.mk clean
#
# CIPFS_LIB_DIR defaults to the repo root (build.rs finds libipfs.a there);
# override to test against an unpacked release asset.

# Works from the repo root AND from rust/ (rust/Makefile includes this
# file and overrides the two path vars).
CARGO_MANIFEST ?= rust/Cargo.toml
BINDINGS_SCRIPT ?= scripts/check_rust_bindings.sh
CIPFS_LIB_DIR ?= $(abspath .)
export CIPFS_LIB_DIR

CARGO ?= cargo
CARGO_INV = $(CARGO) --manifest-path $(CARGO_MANIFEST)

.PHONY: build build-release test test-alignment bindings-check clippy fmt-check publish-dry-run clean

build:
	$(CARGO_INV) build --locked

build-release:
	$(CARGO_INV) build --release --locked

test:
	$(CARGO_INV) test --locked

test-alignment:
	$(CARGO_INV) test --locked --test alignment

bindings-check:
	bash $(BINDINGS_SCRIPT)

clippy:
	$(CARGO_INV) clippy --locked --all-targets -- -D warnings

fmt-check:
	$(CARGO_INV) fmt --all -- --check

publish-dry-run:
	$(CARGO_INV) publish --dry-run --allow-dirty -p cipfs-sys
	@echo "note: cipfs dry-run resolves once cipfs-sys is on crates.io"
	-$(CARGO_INV) publish --dry-run --allow-dirty -p cipfs

clean:
	$(CARGO_INV) clean
