#!/bin/sh
# Gate: the official ipfs-webui's API contract against a live c-ipfs daemon.
# Replicates the exact calls (and Chromium header set) the webui makes; every
# check here was a real browser-found bug (#45):
#   1. sec-ch-ua-mobile: ?0 — '?' in a header value broke request parsing
#   2. repo/stat — the webui/kubo name (we only had stats/repo)
#   3. swarm/peers verbose: Address field must exist (webui indexes it)
#   4. swarm/peers verbose: Latency must be "n/a", never "" (webui regexes it)
set -e
cd "$(dirname "$0")/../.."
CIPFS=./main/ipfs
REPO=/tmp/webui-api-gate
PORT=5098
API=http://127.0.0.1:$PORT/api/v0
BROWSER_HEADERS='-H sec-ch-ua-mobile:?0 -H sec-ch-ua:"Chromium";v="131" -H sec-fetch-mode:cors'

cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null || true
    rm -rf "$REPO"
}
trap cleanup EXIT

rm -rf "$REPO"
IPFS_PATH=$REPO $CIPFS init > /dev/null
# point the API at our test port
sed -i '' "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$PORT|" "$REPO/config" 2>/dev/null || \
    sed -i "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$PORT|" "$REPO/config"
IPFS_PATH=$REPO $CIPFS daemon > /tmp/webui_gate_daemon.log 2>&1 &
DPID=$!
for i in $(seq 1 30); do
    curl -s -m 1 -X POST "$API/version" > /dev/null 2>&1 && break
    sleep 1
done

fail=0

# 1. browser header set (the '?'-in-header parse bug)
code=$(curl -s -m 5 -X POST -o /dev/null -w '%{http_code}' $BROWSER_HEADERS "$API/stats/bw")
[ "$code" = 200 ] && echo "PASS: stats/bw with Chromium header set" || { echo "FAIL: stats/bw browser headers -> $code"; fail=1; }

# 2. repo/stat (kubo/webui name) with kubo field names
out=$(curl -s -m 5 -X POST "$API/repo/stat")
echo "$out" | grep -q '"RepoSize"' && echo "$out" | grep -q '"NumObjects"' \
    && echo "PASS: repo/stat (kubo name + fields)" || { echo "FAIL: repo/stat -> $out"; fail=1; }

# 3+4. swarm/peers verbose shape: Address present, Latency never ""
out=$(curl -s -m 10 -X POST "$API/swarm/peers?verbose=true&identify=true&timeout=10000ms")
if echo "$out" | grep -q '"Peers":\[\]'; then
    echo "SKIP: no connected peers (fresh repo) — Address shape verified in #45 browser run"
else
    echo "$out" | grep -q '"Address"' \
        && echo "PASS: swarm/peers verbose has Address" || { echo "FAIL: no Address in $out"; fail=1; }
fi
echo "$out" | grep -q '"Latency":""' \
    && { echo "FAIL: empty Latency breaks the webui regex"; fail=1; } \
    || echo "PASS: Latency never empty"

# query strings still parse alongside hostile headers
code=$(curl -s -m 5 -X POST -o /dev/null -w '%{http_code}' -H 'sec-ch-ua-mobile:?0' "$API/stats/bw?stream-channels=true&poll=true")
[ "$code" = 200 ] && echo "PASS: query string + '?' header together" || { echo "FAIL: query+header -> $code"; fail=1; }

[ $fail -eq 0 ] && echo "ALL WEBUI API TESTS PASS" || { echo "WEBUI API TESTS FAILED"; exit 1; }
