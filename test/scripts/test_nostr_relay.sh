#!/bin/bash
# NIP-01 relay gate (#38): a c-ipfs daemon serves nostr over websocket.
# Flow: init repo -> enable Nostr.Relay -> daemon -> python WS client checks
# EVENT->OK, duplicate->OK(duplicate), tampered->OK(false),
# REQ(kinds[1])->EVENT+EOSE, REQ(kinds[9999])->EOSE only.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

PORT_WS=17779
PORT_API=17911
PORT_SWARM=14011
REPO=/tmp/nostr_relay_gate
DAEMON_LOG=/tmp/nostr_relay_gate_daemon.log

fail() { echo "FAIL: $1"; [ -n "${DAEMON_PID:-}" ] && kill -9 "$DAEMON_PID" 2>/dev/null; exit 1; }

echo "== building test_nostr_event_gen =="
make -C test HAS_LSQUIC="${HAS_LSQUIC:-true}" test_nostr_event_gen >/tmp/test_nostr_event_gen.build.log 2>&1 || { cat /tmp/test_nostr_event_gen.build.log >&2; fail "build test_nostr_event_gen"; }

EVENT_JSON="$(test/test_nostr_event_gen)" || fail "event generation"
[ -n "$EVENT_JSON" ] || fail "empty event json"

# stale daemons hold ports across runs (env vars are not in cmdlines, so
# pkill -f IPFS_PATH=... never matches — kill by port instead)
for p in $PORT_WS $PORT_API $PORT_SWARM; do lsof -ti tcp:$p 2>/dev/null | xargs kill -9 2>/dev/null; done
rm -rf "$REPO"

IPFS_PATH=$REPO main/ipfs init >/dev/null 2>&1 || fail "init"

python3 - "$REPO/config" "$PORT_WS" "$PORT_API" "$PORT_SWARM" <<'EOF' || fail "config edit"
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

IPFS_PATH=$REPO main/ipfs daemon > "$DAEMON_LOG" 2>&1 &
DAEMON_PID=$!
for i in $(seq 1 30); do
    grep -q "is ready" "$DAEMON_LOG" 2>/dev/null && break
    sleep 0.5
done
grep -q "is ready" "$DAEMON_LOG" || fail "daemon did not start (see $DAEMON_LOG)"

echo "== NIP-01 client checks (ws://127.0.0.1:$PORT_WS) =="
python3 - "$PORT_WS" "$EVENT_JSON" <<'EOF'
import socket, base64, os, struct, json, sys

PORT = int(sys.argv[1])
ev = json.loads(sys.argv[2])

s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
key = base64.b64encode(os.urandom(16)).decode()
s.sendall(("GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\n"
           "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
           "Sec-WebSocket-Version: 13\r\n\r\n" % (PORT, key)).encode())
resp = b""
while b"\r\n\r\n" not in resp:
    resp += s.recv(4096)
assert b"101" in resp.split(b"\r\n")[0], "upgrade refused: %r" % resp[:120]

buf = b""
def send_msg(obj):
    data = json.dumps(obj).encode()
    mask = os.urandom(4)
    hdr = bytearray([0x81])
    n = len(data)
    if n < 126:
        hdr.append(0x80 | n)
    elif n < 65536:
        hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
    else:
        hdr += bytes([0x80 | 127]) + struct.pack(">Q", n)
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

# 1. valid EVENT -> OK true
send_msg(["EVENT", ev])
m = recv_msg()
assert m[0] == "OK" and m[1] == ev["id"] and m[2] is True, "EVENT rejected: %r" % m
print("PASS: EVENT accepted (OK true)")

# 2. same EVENT -> OK true "duplicate:..."
send_msg(["EVENT", ev])
m = recv_msg()
assert m[0] == "OK" and m[2] is True and str(m[3]).startswith("duplicate"), "dup reply: %r" % m
print("PASS: duplicate flagged (OK true duplicate:)")

# 3. tampered signature -> OK false
bad = dict(ev)
sig = list(bad["sig"])
sig[10] = "b" if sig[10] == "a" else "a"
bad["sig"] = "".join(sig)
send_msg(["EVENT", bad])
m = recv_msg()
assert m[0] == "OK" and m[2] is False, "tampered accepted: %r" % m
print("PASS: tampered signature rejected (OK false)")

# 4. REQ kinds [1] -> our EVENT then EOSE
send_msg(["REQ", "sub1", {"kinds": [1]}])
got_event, got_eose = False, False
for _ in range(20):
    m = recv_msg()
    if m[0] == "EVENT" and m[1] == "sub1":
        assert m[2]["id"] == ev["id"], "wrong event: %r" % m[2].get("id")
        got_event = True
    elif m[0] == "EOSE" and m[1] == "sub1":
        got_eose = True
        break
assert got_event and got_eose, "REQ missing event/eose (event=%s eose=%s)" % (got_event, got_eose)
print("PASS: REQ kinds[1] -> EVENT + EOSE")

# 5. REQ kinds [9999] -> EOSE only
send_msg(["REQ", "sub2", {"kinds": [9999]}])
m = recv_msg()
assert m[0] == "EOSE" and m[1] == "sub2", "expected bare EOSE: %r" % m
print("PASS: REQ kinds[9999] -> bare EOSE")

# 6. filter by author (full pubkey) -> EVENT + EOSE
send_msg(["REQ", "sub3", {"authors": [ev["pubkey"]]}])
got_event = False
for _ in range(20):
    m = recv_msg()
    if m[0] == "EVENT" and m[1] == "sub3":
        got_event = True
    elif m[0] == "EOSE" and m[1] == "sub3":
        break
assert got_event, "author filter missed the event"
print("PASS: REQ authors[pubkey] -> EVENT + EOSE")

s.close()
EOF
[ $? -eq 0 ] || fail "client checks"

kill -9 "$DAEMON_PID" 2>/dev/null
wait "$DAEMON_PID" 2>/dev/null

echo "ALL NOSTR RELAY TESTS PASS"
