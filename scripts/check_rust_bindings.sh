#!/usr/bin/env bash
# Bindings freshness: every ipfs_ffi_* function declared in the public
# header must appear in the hand-written Rust bindings. The header is the
# contract; this fails CI when they drift (the pubsub six and the
# init_repo variants were export-only for weeks — this catches that class
# on the Rust side).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
HEADER="${REPO_ROOT}/include/ipfs/ffi/ffi.h"
BINDINGS="${REPO_ROOT}/rust/cipfs-sys/src/lib.rs"

missing=0
while read -r fn; do
    if ! grep -q "pub fn ${fn}\b" "$BINDINGS"; then
        echo "MISSING in rust bindings: $fn"
        missing=$((missing + 1))
    fi
done < <(grep -oE "ipfs_ffi_[a-z_0-9]+\(" "$HEADER" | sed 's/($//;s/(//' | sort -u)

count_header=$(grep -oE "ipfs_ffi_[a-z_0-9]+\(" "$HEADER" | sed 's/(//' | sort -u | wc -l | tr -d ' ')
count_bound=$(grep -cE "pub fn ipfs_ffi_" "$BINDINGS")

if [ "$missing" -gt 0 ]; then
    echo "check_rust_bindings: $missing missing (header $count_header, bound $count_bound)"
    exit 1
fi
echo "check_rust_bindings: OK ($count_bound/$count_header functions bound)"
