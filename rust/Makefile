# Bare `make` in rust/ works; targets live in the root Cargo.mk.
CARGO_MANIFEST := Cargo.toml
BINDINGS_SCRIPT := ../scripts/check_rust_bindings.sh
CIPFS_LIB_DIR ?= $(abspath ..)
include ../Cargo.mk
