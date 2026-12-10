#!/usr/bin/env bash
# WASM Phase A gate (docs/PLAN_LONGTAIL.md §7): builds the emcc codec kit and
# cross-checks its outputs against @multiformats / multiformats, @ipld/dag-cbor,
# @ipld/car, and @helia/unixfs in helia/wasm-codec-test.mjs.
#
# Usage:
#   ./test/scripts/test_wasm_codec.sh [--skip-build]
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"

SKIP_BUILD=0
if [ "${1:-}" = "--skip-build" ]; then
    SKIP_BUILD=1
fi

if [ "$SKIP_BUILD" = "0" ]; then
    if command -v emcc >/dev/null 2>&1; then
        make -C wasm all
    elif command -v docker >/dev/null 2>&1; then
        make -C wasm docker
    else
        echo "error: neither emcc nor docker is available to build wasm/cipfs-codec.wasm" >&2
        exit 1
    fi
fi

if [ ! -f wasm/build/cipfs-codec.wasm ] || [ ! -f wasm/build/cipfs-codec-glue.mjs ]; then
    echo "error: wasm/build/cipfs-codec.wasm or glue missing" >&2
    exit 1
fi

if [ ! -d helia/node_modules/@helia/unixfs ]; then
    (cd helia && npm ci --no-audit --no-fund)
fi

node helia/wasm-codec-test.mjs
