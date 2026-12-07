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
# --manifest-path goes AFTER the subcommand: standard cargo accepts
# both positions, but stricter cargo builds (e.g. huacnlee/cargo) reject
# the global-flag form.
CARGO_INV = $(CARGO)

.PHONY: help build build-release test test-alignment bindings-check clippy fmt-check publish-dry-run clean

# Bare `make -f Cargo.mk` prints this instead of building.
.DEFAULT_GOAL := help

help:
	@echo "rust workspace targets (also: make -C rust <target>):"
	@echo "  build            debug build (all bins)"
	@echo "  build-release    release build (what ships)"
	@echo "  test             full suite vs repo-root libipfs.a"
	@echo "  test-alignment   alignment suite only (rust bins vs C bins)"
	@echo "  bindings-check   header <-> bindings drift gate"
	@echo "  clippy           lints (warnings as errors)"
	@echo "  fmt-check        rustfmt gate"
	@echo "  publish-dry-run  crates.io dry-run (both crates)"
	@echo "  clean            cargo clean"
	@echo ""
	@echo "CIPFS_LIB_DIR=$(CIPFS_LIB_DIR)"

build:
	$(CARGO) build --manifest-path $(CARGO_MANIFEST) --locked

build-release:
	$(CARGO) build --manifest-path $(CARGO_MANIFEST) --release --locked

test:
	$(CARGO) test --manifest-path $(CARGO_MANIFEST) --locked

test-alignment:
	$(CARGO) test --manifest-path $(CARGO_MANIFEST) --locked --test alignment

bindings-check:
	bash $(BINDINGS_SCRIPT)

clippy:
	$(CARGO) clippy --manifest-path $(CARGO_MANIFEST) --locked --all-targets -- -D warnings

fmt-check:
	$(CARGO) fmt --manifest-path $(CARGO_MANIFEST) --all -- --check

publish-dry-run:
	$(CARGO) publish --manifest-path $(CARGO_MANIFEST) --dry-run --allow-dirty -p cipfs-sys
	@echo "note: cipfs dry-run resolves once cipfs-sys is on crates.io"
	-$(CARGO) publish --manifest-path $(CARGO_MANIFEST) --dry-run --allow-dirty -p cipfs

clean:
	$(CARGO) clean --manifest-path $(CARGO_MANIFEST)
