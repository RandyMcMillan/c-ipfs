#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# latency-bench.sh — transport latency benchmarks for a c-ipfs node:
# swarm ping RTT to a peer, pubsub publish->receive round trip, and
# add/cat API round trips. Point API at the local node's HTTP API and
# PEER at the remote peer's multiaddr (LAN or DigitalOcean).
#
#   ./scripts/latency-bench.sh /ip4/192.168.1.75/tcp/6331/p2p/<ID>
#   API=127.0.0.1:5011 COUNT=20 ./scripts/latency-bench.sh /ip4/209.38.92.146/tcp/4001/p2p/<ID>
#
# The remote side needs no tooling beyond a running node: the pubsub RTT
# is measured by subscribing locally and having the ping loop's publish
# echo back through the mesh (the remote forwards, we time the return).
set -e
API=${API:-127.0.0.1:5011}
COUNT=${COUNT:-10}
PEER=${1:?usage: latency-bench.sh <peer-multiaddr>}

mb() {
    python3 - "$1" <<'PYEOF'
import base64, sys
print('u' + base64.urlsafe_b64encode(sys.argv[1].encode()).rstrip(b'=').decode())
PYEOF
}

now_ms() {
    python3 -c 'import time; print(int(time.time()*1000))'
}

echo "== latency-bench: API=$API peer=$PEER count=$COUNT"

# 1. connect
T0=$(now_ms)
curl -s -m 15 -X POST "http://$API/api/v0/swarm/connect?arg=$PEER" > /dev/null || {
    echo "connect FAILED"; exit 1; }
T1=$(now_ms)
echo "connect (dial+handshake, warm cache may be faster): $((T1 - T0)) ms"

# 2. swarm ping RTT (kubo-compat /api/v0/ping)
echo "== swarm ping:"
curl -s -m 30 -X POST "http://$API/api/v0/ping?arg=$PEER&count=$COUNT" 2>/dev/null \
    | python3 -c '
import json, sys
rtts = []
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        d = json.loads(line)
    except ValueError:
        continue
    if d.get("Success") and d.get("Time") is not None:
        rtts.append(int(d["Time"]) / 1e6)
if rtts:
    rtts.sort()
    n = len(rtts)
    print(f"  ping x{n}: min={rtts[0]:.1f}ms med={rtts[n//2]:.1f}ms max={rtts[-1]:.1f}ms")
else:
    print("  ping: no successful pongs (peer unreachable or ping unsupported)")
'

# 3. pubsub publish->receive RTT (self-echo through the mesh: our own
#    publish is delivered back to our local sub by the hub, and any remote
#    mesh echo path adds its hop time — measures the full local+mesh loop)
T=$(mb bench-latency)
curl -s -N -m 60 -X POST "http://$API/api/v0/pubsub/sub?arg=$T" > /tmp/lat_bench_sub.jsonl 2>&1 &
SUBPID=$!
sleep 2
echo "== pubsub publish->receive:"
python3 - "$API" "$T" "$COUNT" <<'PYEOF'
import base64, json, subprocess, sys, time
api, topic, count = sys.argv[1], sys.argv[2], int(sys.argv[3])
rtts = []
for i in range(count):
    payload = f"bench-{i}-{time.time()}"
    t0 = time.time()
    subprocess.run(
        ["curl", "-s", "-m", "10", "-o", "/dev/null", "-X", "POST",
         "-F", "file=@-", f"http://{api}/api/v0/pubsub/pub?arg={topic}"],
        input=payload.encode(), check=False)
    # wait for the echo line to appear in the sub file
    deadline = time.time() + 10
    seen = False
    while time.time() < deadline:
        try:
            with open("/tmp/lat_bench_sub.jsonl") as f:
                if f.read().count('"data"') > i:
                    seen = True
                    break
        except OSError:
            pass
        time.sleep(0.01)
    if seen:
        rtts.append((time.time() - t0) * 1000)
rtts.sort()
if rtts:
    n = len(rtts)
    print(f"  pubsub x{n}: min={rtts[0]:.1f}ms med={rtts[n//2]:.1f}ms max={rtts[-1]:.1f}ms")
else:
    print("  pubsub: no echoes received")
PYEOF
kill $SUBPID 2>/dev/null || true

# 4. add/cat round trip (1 KiB)
echo "== add/cat round trip (1KiB):"
HEAD=$(head -c 1024 /dev/urandom | base64 | head -c 1024)
T0=$(now_ms)
CID=$(printf '%s' "$HEAD" | curl -s -m 15 -X POST --data-binary @- "http://$API/api/v0/add" | sed 's/.*"Hash":"\([^"]*\)".*/\1/')
T1=$(now_ms)
curl -s -m 15 "http://$API/api/v0/cat?arg=$CID" > /dev/null
T2=$(now_ms)
echo "  add: $((T1 - T0)) ms   cat: $((T2 - T1)) ms   cid: $CID"

echo "== done"
