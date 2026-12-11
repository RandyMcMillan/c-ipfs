#!/usr/bin/env bash
# End-to-end GitHub Pages -> c-ipfs -> browser WASM interop gate:
# resolves repo-manifest.json + repo.car from the deployed GitHub Pages site,
# extracts the docs/wasm/ DAG, imports it into an isolated c-ipfs repo, serves
# it over the c-ipfs HTTP gateway, and runs the headless-Chrome playground
# interop gate against that gateway URL.
#
# Env overrides:
#   IPFS_BIN             c-ipfs binary (default ./main/ipfs)
#   PAGES_MANIFEST_URL   default https://randymcmillan.github.io/c-ipfs/repo-manifest.json
#   PAGES_CAR_FILE       use a pre-downloaded repo.car instead of fetching
#   WASM_PAGES_WORK      scratch dir (default /tmp/cipfs-wasm-pages)
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"

IPFS_BIN="${IPFS_BIN:-$ROOT/main/ipfs}"
MANIFEST_URL="${PAGES_MANIFEST_URL:-https://randymcmillan.github.io/c-ipfs/repo-manifest.json}"
WORK="${WASM_PAGES_WORK:-/tmp/cipfs-wasm-pages}"
REPO="$WORK/repo"
API_PORT="${WASM_PAGES_API_PORT:-15011}"
SWARM_PORT="${WASM_PAGES_SWARM_PORT:-14001}"
GW_PORT="${WASM_PAGES_GW_PORT:-18080}"

ROOT_CID=$(curl -fsSL --max-time 30 "$MANIFEST_URL" | python3 -c "import json,sys; print(json.load(sys.stdin)['root'])")
rm -rf "$WORK"
PAGES_MANIFEST_URL="$MANIFEST_URL" PAGES_CAR_FILE="${PAGES_CAR_FILE:-}" WASM_PAGES_WORK="$WORK" \
    node test/scripts/test_wasm_pages_car.mjs

export IPFS_PATH="$REPO"
"$IPFS_BIN" init >/dev/null
python3 - "$REPO/config" "$API_PORT" "$SWARM_PORT" "$GW_PORT" <<'EOF'
import json, sys
p, api, sw, gw = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = f'/ip4/127.0.0.1/tcp/{api}'
c['Addresses']['Swarm'] = [f'/ip4/127.0.0.1/tcp/{sw}']
c['Addresses']['Gateway'] = f'/ip4/127.0.0.1/tcp/{gw}'
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
EOF

"$IPFS_BIN" dag import "$WORK/docs-wasm.car"
"$IPFS_BIN" daemon >"$WORK/daemon.log" 2>&1 &
DPID=$!
trap 'kill -9 "$DPID" 2>/dev/null || true' EXIT

READY=0
for _ in $(seq 1 40); do
    if curl -fs -o /dev/null --max-time 2 "http://127.0.0.1:$GW_PORT/ipfs/$ROOT_CID/docs/wasm/index.html"; then
        READY=1
        break
    fi
    sleep 0.25
done
if [ "$READY" != "1" ]; then
    echo "error: c-ipfs gateway did not serve docs/wasm/index.html (see $WORK/daemon.log)" >&2
    exit 1
fi

./test/scripts/test_wasm_pages.sh --url "http://127.0.0.1:$GW_PORT/ipfs/$ROOT_CID/docs/wasm/" \
    --expect-version "$(cat "$WORK/pages-version.txt")"
