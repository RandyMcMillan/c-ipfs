#!/usr/bin/env bash
# Real-browser interop gate for the GitHub Pages WASM playground
# (docs/wasm/index.html). Defaults to serving docs/wasm/ over local HTTP.
# To test the deployed site, serve its root CID via an IPFS gateway:
#   ./test/scripts/test_wasm_pages_car.sh   # Pages repo.car -> c-ipfs gateway
#   ./test/scripts/test_wasm_pages.sh --from-pages-manifest https://randymcmillan.github.io/c-ipfs/repo-manifest.json --gateway http://209.38.92.146:8080
# Needs Chrome/Chromium (CHROME_BIN overrides autodetect).
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"

if [ ! -d helia/node_modules/puppeteer-core ]; then
    (cd helia && npm ci --no-audit --no-fund)
fi

exec node test/scripts/test_wasm_pages.mjs "$@"
