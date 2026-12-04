#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Gate: the official ipfs-webui's API contract against a live daemon.
# Replicates the exact calls (and Chromium header set) the webui makes; every
# check here was a real browser-found bug (#45):
#   1. sec-ch-ua-mobile: ?0 — '?' in a header value broke request parsing
#   2. repo/stat — the webui/kubo name (we only had stats/repo)
#   3. swarm/peers verbose: Address field must exist (webui indexes it)
#   4. swarm/peers verbose: Latency must be "n/a", never "" (webui regexes it)
#
# Binary-swap differential: pass ANY kubo-compatible binary as $1 — kubo
# itself is the control that proves the gate encodes kubo's real behavior.
#   ./test/scripts/test_webui_api.sh                      # ./main/ipfs
#   ./test/scripts/test_webui_api.sh /opt/homebrew/bin/ipfs 5099   # kubo control
set -e
cd "$(dirname "$0")/../.."
CIPFS=${1:-./main/ipfs}
REPO=${REPO:-/tmp/webui-api-gate}
PORT=${2:-5098}
API=http://127.0.0.1:$PORT/api/v0
BROWSER_HEADERS='-H sec-ch-ua-mobile:?0 -H sec-ch-ua:"Chromium";v="131" -H sec-fetch-mode:cors'

cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null || true
    rm -rf "$REPO"
}
trap cleanup EXIT

rm -rf "$REPO"
IPFS_PATH=$REPO $CIPFS init > /dev/null 2>&1 || IPFS_PATH=$REPO $CIPFS init > /dev/null
# point the API at our test port; remap kubo's gateway too (8080 is often
# taken on dev machines and kubo treats a gateway bind failure as fatal —
# c-ipfs configs have no Gateway line, the sed is a no-op there)
GWPORT=$((PORT + 1000))
SWPORT=$((PORT + 2000))
sed -i '' -e "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$PORT|" \
          -e "s|/ip4/127.0.0.1/tcp/8080|/ip4/127.0.0.1/tcp/$GWPORT|" \
          -e "s|/tcp/4001|/tcp/$SWPORT|g" -e "s|/udp/4001|/udp/$SWPORT|g" "$REPO/config" 2>/dev/null || \
sed -i    -e "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$PORT|" \
          -e "s|/ip4/127.0.0.1/tcp/8080|/ip4/127.0.0.1/tcp/$GWPORT|" \
          -e "s|/tcp/4001|/tcp/$SWPORT|g" -e "s|/udp/4001|/udp/$SWPORT|g" "$REPO/config"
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

# 3+4. swarm/peers verbose shape: kubo nests identify data (Identify.Addresses;
# there is NO top-level Address — the kubo control run proved this), and
# Latency is never "" (the webui regexes it)
out=$(curl -s -m 10 -X POST "$API/swarm/peers?verbose=true&identify=true&timeout=10000ms")
if echo "$out" | grep -q '"Peers":\[\]'; then
    echo "SKIP: no connected peers (fresh repo) — verbose shape verified in #45 browser run"
else
    echo "$out" | grep -q '"Identify"' && echo "$out" | grep -q '"Addresses"' \
        && echo "PASS: swarm/peers verbose nests Identify.Addresses (kubo shape)" \
        || { echo "FAIL: no Identify.Addresses in $out"; fail=1; }
    # helia leg: run the payload through the same JS stack the webui's
    # rpc-client uses (@multiformats/multiaddr + @libp2p/peer-id from
    # ./helia/node_modules) — skips cleanly when helia isn't installed
    if [ -d helia/node_modules/@multiformats ]; then
        echo "$out" > /tmp/webui_gate_peers.json
        if (cd helia && PEERS_JSON=/tmp/webui_gate_peers.json node --input-type=module -e "$(cat ../test/scripts/webui_peers_shape.mjs)"); then
            echo "PASS: peers JSON parses through the helia/libp2p-js stack"
        else
            echo "FAIL: peers JSON breaks the webui's JS stack"; fail=1
        fi
    fi
fi
echo "$out" | grep -q '"Latency":""' \
    && { echo "FAIL: empty Latency breaks the webui regex"; fail=1; } \
    || echo "PASS: Latency never empty"

# query strings still parse alongside hostile headers (no poll=true: kubo
# would stream forever and -m's exit code would trip set -e)
code=$(curl -s -m 5 -X POST -o /dev/null -w '%{http_code}' -H 'sec-ch-ua-mobile:?0' "$API/stats/bw?stream-channels=true" || true)
[ "$code" = 200 ] && echo "PASS: query string + '?' header together" || { echo "FAIL: query+header -> $code"; fail=1; }

# malformed dht keys must 404, not kill the daemon (bad-free abort found
# 2026-12-03: one /api/v0/dht/get with a non-CID key crashed the node)
curl -s -m 10 -X POST -o /dev/null "$API/dht/get?arg=notacid" || true
curl -s -m 10 -X POST -o /dev/null "$API/dht/provide?arg=notacid" || true
code=$(curl -s -m 5 -X POST -o /dev/null -w '%{http_code}' "$API/version" || true)
[ "$code" = 200 ] && echo "PASS: daemon survives malformed dht keys" || { echo "FAIL: daemon died on a bad dht key"; fail=1; }

[ $fail -eq 0 ] && echo "ALL WEBUI API TESTS PASS" || { echo "WEBUI API TESTS FAILED"; exit 1; }
