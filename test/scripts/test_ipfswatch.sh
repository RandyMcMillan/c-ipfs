#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Gate: ipfswatch (kubo-semantics fs watcher) against a live daemon.
#   1. --once adds every file under the path and prints kubo-shaped JSON
#   2. watch mode adds a NEW file within one poll interval
#   3. watch mode re-adds a MODIFIED file (new Hash)
set -e
cd "$(dirname "$0")/../.."
CIPFS=${1:-./main/ipfs}
IPFSWATCH=./main/ipfswatch
REPO=/tmp/ipfswatch-gate-repo
DIR=/tmp/ipfswatch-gate-dir
API=5497

cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null || true
    [ -n "$WPID" ] && kill "$WPID" 2>/dev/null || true
    rm -rf "$REPO" "$DIR"
}
trap cleanup EXIT

rm -rf "$REPO" "$DIR"
mkdir -p "$DIR"
printf 'watch gate baseline\n' > "$DIR/base.txt"
IPFS_PATH=$REPO $CIPFS init > /dev/null 2>&1 || IPFS_PATH=$REPO $CIPFS init > /dev/null
python3 - "$REPO" "$API" <<'PYEOF'
import json, sys
p = sys.argv[1] + '/config'
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/' + sys.argv[2]
c['Addresses']['Swarm'] = ['/ip4/127.0.0.1/tcp/' + str(int(sys.argv[2]) + 1000)]
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
IPFS_PATH=$REPO $CIPFS daemon > /tmp/ipfswatch_gate_daemon.log 2>&1 &
DPID=$!
for i in $(seq 1 30); do
    curl -s -m 1 -X POST "http://127.0.0.1:$API/api/v0/version" > /dev/null 2>&1 && break
    sleep 1
done

fail=0

# 1. --once
out=$($IPFSWATCH --api 127.0.0.1:$API --once "$DIR" 2>/dev/null)
echo "$out" | grep -q '"Hash":"Qm' \
    && echo "PASS: --once added existing file (kubo-shaped Hash line)" \
    || { echo "FAIL: --once -> $out"; fail=1; }

# 2+3. watch mode: new file, then modify it
$IPFSWATCH --api 127.0.0.1:$API --interval 200 "$DIR" > /tmp/ipfswatch_gate_watch.out 2>/dev/null &
WPID=$!
sleep 1
printf 'new file one\n' > "$DIR/new1.txt"
for i in $(seq 1 20); do
    grep -q '"Hash"' /tmp/ipfswatch_gate_watch.out 2>/dev/null && break
    sleep 0.5
done
N1=$(grep -c '"Hash"' /tmp/ipfswatch_gate_watch.out 2>/dev/null || echo 0)
[ "$N1" -ge 1 ] \
    && echo "PASS: watch mode added the new file" \
    || { echo "FAIL: watch mode saw no add for the new file"; fail=1; }

H1=$(grep -o '"Hash":"[^"]*"' /tmp/ipfswatch_gate_watch.out | tail -1)
printf 'new file one CHANGED\n' > "$DIR/new1.txt"
for i in $(seq 1 20); do
    N2=$(grep -c '"Hash"' /tmp/ipfswatch_gate_watch.out 2>/dev/null || echo 0)
    [ "$N2" -ge 2 ] && break
    sleep 0.5
done
H2=$(grep -o '"Hash":"[^"]*"' /tmp/ipfswatch_gate_watch.out | tail -1)
N2=$(grep -c '"Hash"' /tmp/ipfswatch_gate_watch.out 2>/dev/null || echo 0)
if [ "$N2" -ge 2 ] && [ "$H1" != "$H2" ]; then
    echo "PASS: modification re-added with a new Hash ($H1 -> $H2)"
else
    echo "FAIL: modification -> count=$N2 h1=$H1 h2=$H2"
    fail=1
fi

[ $fail -eq 0 ] && echo "ALL IPFSWATCH TESTS PASS" || { echo "IPFSWATCH TESTS FAILED"; exit 1; }
exit 0
