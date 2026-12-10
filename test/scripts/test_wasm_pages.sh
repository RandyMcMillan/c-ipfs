#!/usr/bin/env bash
# Real-browser interop gate for the GitHub Pages WASM playground
# (docs/wasm/index.html). Defaults to serving docs/wasm/ over local HTTP;
# pass --url https://randymcmillan.github.io/c-ipfs/wasm/ to test the live
# deployed site. Needs Chrome/Chromium (CHROME_BIN overrides autodetect).
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"

if [ ! -d helia/node_modules/puppeteer-core ]; then
    (cd helia && npm ci --no-audit --no-fund)
fi

exec node test/scripts/test_wasm_pages.mjs "$@"
