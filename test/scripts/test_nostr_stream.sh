#!/bin/bash
# /nostr/1.0.0 stream protocol + gossipsub bridge gate (#37a/#37b-inbound).
#
# Part 1 (stream): a v2-stack client dials daemon A on /nostr/1.0.0 and runs
# the NIP-01 flow (EVENT -> OK, duplicate, REQ -> EVENT+EOSE).
# Part 2 (bridge): node B publishes a nostr event JSON on gossipsub topic
# "nostr" to A; A's bridge stores it; verified via A's ws relay REQ.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

PORT_WS=17781
PORT_API=17913
PORT_SWARM=14013
REPO_A=/tmp/nostr_stream_gate_a
REPO_B=/tmp/nostr_stream_gate_b
REPO_C=/tmp/nostr_stream_gate_c
LOG_A=/tmp/nostr_stream_gate_a.log

fail() { echo "FAIL: $1"; [ -n "${DAEMON_PID:-}" ] && kill -9 "$DAEMON_PID" 2>/dev/null; exit 1; }

echo "== building gates =="
make -C test HAS_LSQUIC="${HAS_LSQUIC:-true}" test_nostr_stream_client test_nostr_event_gen >/tmp/test_nostr_stream.build.log 2>&1 || { cat /tmp/test_nostr_stream.build.log >&2; fail "build gates"; }

EVENT1="$(test/test_nostr_event_gen)" || fail "event1 gen"
EVENT2="$(test/test_nostr_event_gen)" || fail "event2 gen"

# stale daemons hold ports across runs (env vars are not in cmdlines, so
# pkill -f IPFS_PATH=... never matches — kill by port instead)
for p in $PORT_WS $PORT_API $PORT_SWARM; do lsof -ti tcp:$p 2>/dev/null | xargs kill -9 2>/dev/null; done
rm -rf "$REPO_A" "$REPO_B" "$REPO_C"

IPFS_PATH=$REPO_A main/ipfs init >/dev/null 2>&1 || fail "init A"
IPFS_PATH=$REPO_B main/ipfs init >/dev/null 2>&1 || fail "init B"
IPFS_PATH=$REPO_C main/ipfs init >/dev/null 2>&1 || fail "init C"

python3 - "$REPO_A/config" "$PORT_WS" "$PORT_API" "$PORT_SWARM" <<'EOF' || fail "config A"
import json, sys
path, ws, api, swarm = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
with open(path) as f:
    c = json.load(f)
c.setdefault("Nostr", {}).setdefault("Relay", {})
c["Nostr"]["Relay"]["Enabled"] = True
c["Nostr"]["Relay"]["Port"] = ws
c["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/%d" % api
c["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/%d" % swarm]
c["Bootstrap"] = []
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
with open(path, "w") as f:
    json.dump(c, f, indent=1)
EOF
for r in "$REPO_B" "$REPO_C"; do
    python3 - "$r/config" <<'EOF' || fail "config B/C"
import json, sys
with open(sys.argv[1]) as f:
    c = json.load(f)
c["Bootstrap"] = []
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
with open(sys.argv[1], "w") as f:
    json.dump(c, f, indent=1)
EOF
done

IPFS_PATH=$REPO_A main/ipfs daemon > "$LOG_A" 2>&1 &
DAEMON_PID=$!
for i in $(seq 1 30); do
    grep -q "is ready" "$LOG_A" 2>/dev/null && break
    sleep 0.5
done
grep -q "is ready" "$LOG_A" || fail "daemon A did not start (see $LOG_A)"
A_ID=$(sed -n 's/.*Daemon for \([^ ]*\) is ready.*/\1/p' "$LOG_A" | head -1)
[ -n "$A_ID" ] || fail "no peer id in daemon log"
A_ADDR="/ip4/127.0.0.1/tcp/$PORT_SWARM/p2p/$A_ID"
echo "== daemon A: $A_ADDR =="

echo "== part 1: /nostr/1.0.0 stream protocol =="
IPFS_PATH=$REPO_C test/test_nostr_stream_client "$REPO_C" "$A_ADDR" "$EVENT1" || fail "stream client"

echo "== part 2: gossipsub topic \"nostr\" bridge =="
EVENT2_ID=$(python3 -c "import json,sys; print(json.loads(sys.argv[1])['id'])" "$EVENT2")
IPFS_PATH=$REPO_B main/ipfs pubsub pub "$A_ADDR" nostr "$EVENT2" >/dev/null 2>&1 || fail "pubsub pub"
sleep 2

python3 - "$PORT_WS" "$EVENT2_ID" <<'EOF' || fail "bridge check"
import socket, base64, os, struct, json, sys

PORT, want_id = int(sys.argv[1]), sys.argv[2]
s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
key = base64.b64encode(os.urandom(16)).decode()
s.sendall(("GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\n"
           "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
           "Sec-WebSocket-Version: 13\r\n\r\n" % (PORT, key)).encode())
resp = b""
while b"\r\n\r\n" not in resp:
    resp += s.recv(4096)
assert b"101" in resp.split(b"\r\n")[0], "upgrade refused"

buf = b""
def send_msg(obj):
    data = json.dumps(obj).encode()
    mask = os.urandom(4)
    hdr = bytearray([0x81])
    n = len(data)
    if n < 126:
        hdr.append(0x80 | n)
    else:
        hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
    hdr += mask
    s.sendall(bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

def need(n):
    global buf
    while len(buf) < n:
        chunk = s.recv(65536)
        if not chunk:
            raise EOFError("closed")
        buf += chunk
    out, buf = buf[:n], buf[n:]
    return out

def recv_msg(timeout=10):
    s.settimeout(timeout)
    hdr = need(2)
    ln = hdr[1] & 0x7F
    if ln == 126:
        ln = struct.unpack(">H", need(2))[0]
    elif ln == 127:
        ln = struct.unpack(">Q", need(8))[0]
    return json.loads(need(ln).decode())

send_msg(["REQ", "bridge", {"ids": [want_id]}])
found = False
for _ in range(10):
    m = recv_msg()
    if m[0] == "EVENT" and m[1] == "bridge" and m[2]["id"] == want_id:
        found = True
    elif m[0] == "EOSE":
        break
assert found, "bridged event %s not in A's store" % want_id
print("PASS: gossipsub \"nostr\" publish landed in A's event store (id %s…)" % want_id[:12])
s.close()
EOF

kill -9 "$DAEMON_PID" 2>/dev/null
wait "$DAEMON_PID" 2>/dev/null

echo "ALL NOSTR STREAM/BRIDGE TESTS PASS"
