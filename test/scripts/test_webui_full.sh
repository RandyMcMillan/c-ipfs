#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Full local WebUI interop test (#45): the OFFICIAL ipfs-webui, served
# same-origin, against a live c-ipfs daemon — no manual steps.
#
#   ./test/scripts/test_webui_full.sh            # gate through the proxy
#   OPEN=1 ./test/scripts/test_webui_full.sh     # ...and open a browser tab
#
# Flow:
#   1. fetch the webui release CAR (dist ships only a .car since v4.x)
#   2. extract it with c-ipfs ITSELF (dag import + get) — the test UI is
#      served from content c-ipfs decoded; kubo is the fallback extractor
#   3. start a throwaway-repo daemon + the same-origin proxy
#   4. run the webui API contract gate THROUGH the proxy (the browser path)
set -e
cd "$(dirname "$0")/../.."
CIPFS=${1:-./main/ipfs}
case "$CIPFS" in /*) ;; *) CIPFS="$(pwd)/${CIPFS#./}" ;; esac
KUBO=${KUBO:-/opt/homebrew/bin/ipfs}
DIST=${DIST:-/tmp/webui-dist}
PROXY_PORT=${PROXY_PORT:-8899}
API_PORT=${API_PORT:-5097}
REPO=/tmp/webui-full-repo
CAR_URL="https://github.com/ipfs/ipfs-webui/releases/download/v4.13.0/ipfs-webui%40v4.13.0.car"
WEBUI_ROOT=bafybeiciqeyipumpmhxzlxnbqdbbv6u5uij4hy4wax64dmj7kvrhusiq6y

cleanup() {
    [ -n "$PPID2" ] && kill "$PPID2" 2>/dev/null || true
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null || true
    rm -rf "$REPO" /tmp/webui-car-repo
}
trap cleanup EXIT

# 1. webui CAR
if [ ! -f /tmp/webui.car ]; then
    echo "== fetching webui CAR"
    curl -sL -o /tmp/webui.car "$CAR_URL"
fi

# 2. extract — c-ipfs first (self-hosted: dag import + get), kubo fallback
if [ ! -f "$DIST/index.html" ]; then
    echo "== extracting webui dist"
    rm -rf "$DIST" /tmp/webui-car-repo
    if IPFS_PATH=/tmp/webui-car-repo $CIPFS init > /dev/null 2>&1 &&
       IPFS_PATH=/tmp/webui-car-repo $CIPFS dag import /tmp/webui.car > /dev/null 2>&1 &&
       (cd /tmp && IPFS_PATH=/tmp/webui-car-repo "$CIPFS" get "$WEBUI_ROOT" -o "$DIST" > /dev/null 2>&1) &&
       [ -f "$DIST/index.html" ]; then
        echo "   extracted by c-ipfs (dag import + get)"
    else
        echo "   c-ipfs extraction failed — falling back to kubo"
        command -v "$KUBO" > /dev/null || { echo "FAIL: no extractor for the webui CAR"; exit 1; }
        rm -rf "$DIST" /tmp/webui-car-repo
        IPFS_PATH=/tmp/webui-car-repo "$KUBO" init --profile=lowpower > /dev/null
        IPFS_PATH=/tmp/webui-car-repo "$KUBO" dag import /tmp/webui.car > /dev/null
        IPFS_PATH=/tmp/webui-car-repo "$KUBO" get "$WEBUI_ROOT" -o "$DIST" > /dev/null
    fi
fi
[ -f "$DIST/index.html" ] || { echo "FAIL: no webui dist at $DIST"; exit 1; }

# 3. daemon + proxy
rm -rf "$REPO"
IPFS_PATH=$REPO $CIPFS init > /dev/null 2>&1
sed -i '' "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$API_PORT|" "$REPO/config" 2>/dev/null || \
    sed -i "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/$API_PORT|" "$REPO/config"
IPFS_PATH=$REPO $CIPFS daemon > /tmp/webui_full_daemon.log 2>&1 &
DPID=$!
python3 test/scripts/webui_proxy.py "$PROXY_PORT" "$DIST" "http://127.0.0.1:$API_PORT" > /tmp/webui_full_proxy.log 2>&1 &
PPID2=$!
for i in $(seq 1 30); do
    curl -s -m 1 -X POST "http://127.0.0.1:$PROXY_PORT/api/v0/version" > /dev/null 2>&1 && break
    sleep 1
done

# 4. the contract gate, THROUGH the proxy (same-origin, like the browser)
code=$(curl -s -m 5 -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PROXY_PORT/")
[ "$code" = 200 ] && echo "PASS: webui dist served" || { echo "FAIL: dist -> $code"; exit 1; }
code=$(curl -s -m 5 -X POST -H 'sec-ch-ua-mobile:?0' -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PROXY_PORT/api/v0/stats/bw")
[ "$code" = 200 ] && echo "PASS: API through the proxy with browser headers" || { echo "FAIL: proxied API -> $code"; exit 1; }

echo "webui: http://127.0.0.1:$PROXY_PORT  (daemon api :$API_PORT)"
[ "$OPEN" = 1 ] && open "http://127.0.0.1:$PROXY_PORT"
echo "ALL WEBUI FULL TESTS PASS"
