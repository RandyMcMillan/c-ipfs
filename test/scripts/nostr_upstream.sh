#!/usr/bin/env bash
# Build upstream jb55/nostril at a pinned commit and print the binary path.
# The nostril SUBMODULE was removed from c-ipfs; the differential gates now
# test against TRUE upstream (more independent than our old fork ever was).
# The build is cached in NOSTRIL_UPSTREAM_DIR across runs; CI caches that
# directory keyed on the pin.
set -euo pipefail

# Pin file is the single source of truth (committed, reviewed, cache-busting);
# NOSTRIL_UPSTREAM_PIN env still overrides for experiments.
_PIN_FILE="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/test/nostr-upstream.pin"
_PIN_DEFAULT="$(tr -d '[:space:]' < "${_PIN_FILE}" 2>/dev/null || true)"
if [ -z "${_PIN_DEFAULT}" ]; then
    echo "error: ${_PIN_FILE} missing or empty" >&2
    exit 1
fi
NOSTRIL_UPSTREAM_PIN="${NOSTRIL_UPSTREAM_PIN:-${_PIN_DEFAULT}}"
NOSTRIL_UPSTREAM_DIR="${NOSTRIL_UPSTREAM_DIR:-${TMPDIR:-/tmp}/nostril-upstream-${NOSTRIL_UPSTREAM_PIN}}"

if [ ! -x "${NOSTRIL_UPSTREAM_DIR}/nostril" ]; then
    rm -rf "$NOSTRIL_UPSTREAM_DIR"
    echo "cloning upstream jb55/nostril @ ${NOSTRIL_UPSTREAM_PIN}" >&2
    git clone --quiet https://github.com/jb55/nostril.git "$NOSTRIL_UPSTREAM_DIR" >&2
    git -C "$NOSTRIL_UPSTREAM_DIR" checkout --quiet "$NOSTRIL_UPSTREAM_PIN" >&2
    git -C "$NOSTRIL_UPSTREAM_DIR" submodule update --init --recursive --quiet >&2
    # -j1: secp256k1's libtool build races under -j (same note as our tree)
    make -C "$NOSTRIL_UPSTREAM_DIR" -j1 >&2
fi

if [ ! -x "${NOSTRIL_UPSTREAM_DIR}/nostril" ]; then
    echo "error: upstream nostril binary missing after build" >&2
    exit 1
fi
echo "${NOSTRIL_UPSTREAM_DIR}/nostril"
