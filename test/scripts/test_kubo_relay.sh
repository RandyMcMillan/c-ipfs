#!/bin/bash
# Kubo <-> c-ipfs circuit relay v2 end-to-end:
#
#   R = c-ipfs daemon (relay hop/stop + autonat dial-back handlers)
#   A = kubo, no listen addrs (AutoNAT verdict: private via R's dial-back
#       failure) -> uses R as a static relay -> reserves -> gets
#       /p2p-circuit addrs
#   B = kubo, dials A through R's circuit -> ping over the relay
#
# Usage: test/scripts/test_kubo_relay.sh <c-ipfs-binary> <kubo-binary>
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

ROOT_R=$(mktemp -d /tmp/kubrelyr.XXXXXX)
ROOT_A=$(mktemp -d /tmp/kubrelA.XXXXXX)
ROOT_B=$(mktemp -d /tmp/kubrelB.XXXXXX)
LOG_R="$ROOT_R/daemon.log"
LOG_A="$ROOT_A/daemon.log"
LOG_B="$ROOT_B/daemon.log"
PID_R=""; PID_A=""; PID_B=""

fail() {
    echo "FAIL: $1" >&2
    # Preserve the daemon logs verbatim — the GH log stream mangles/drops
    # bursts; the workflow uploads ci-fail-logs/ as an artifact on failure.
    mkdir -p ci-fail-logs
    cp "$LOG_R" ci-fail-logs/R-cipfs-relay.log 2>/dev/null || true
    cp "$LOG_A" ci-fail-logs/A-kubo-client.log 2>/dev/null || true
    cp "$LOG_B" ci-fail-logs/B-kubo-dialer.log 2>/dev/null || true
    for who in R:$PID_R A:$PID_A B:$PID_B; do
        n=${who%%:*}; p=${who##*:}
        if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then
            echo "$n (pid $p) alive" >&2
        else
            echo "$n (pid $p) DEAD" >&2
        fi
    done
    ps -o pid,stat,etime,wchan:30,command -p "$PID_R,$PID_A,$PID_B" >&2 2>/dev/null \
        || ps -o pid,stat,etime,command -p "$PID_R" -p "$PID_A" -p "$PID_B" >&2 2>/dev/null || true
    ls -la "$LOG_R" "$LOG_A" "$LOG_B" >&2 2>/dev/null || true
    # A is a Go process: SIGQUIT dumps every goroutine stack to its stderr
    # (LOG_A) — shows exactly where autonat/autorelay/API are blocked.
    if [ -n "$PID_A" ] && kill -0 "$PID_A" 2>/dev/null; then
        kill -QUIT "$PID_A" 2>/dev/null || true
        sleep 2
        echo "--- A goroutine dump (tail) ---" >&2
        tail -n 80 "$LOG_A" >&2 2>/dev/null || true
    fi
    echo "--- R (c-ipfs relay) log tail (raw) ---" >&2; tail -n 30 "$LOG_R" 2>/dev/null >&2 || true
    echo "--- A (kubo behind relay) log tail (raw) ---" >&2; tail -n 30 "$LOG_A" 2>/dev/null >&2 || true
    echo "--- A id (protocols; stderr shown) ---" >&2
    IPFS_PATH="$ROOT_A" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5113 >&2 2>&1 || true
    echo "--- A swarm addrs ---" >&2
    IPFS_PATH="$ROOT_A" "$KUBO" swarm addrs --api=/ip4/127.0.0.1/tcp/5113 2>/dev/null >&2 || true
    echo "--- A connections to R ---" >&2
    IPFS_PATH="$ROOT_A" "$KUBO" swarm peers --api=/ip4/127.0.0.1/tcp/5113 2>/dev/null >&2 || true
    exit 1
}

cleanup() {
    [ -n "$PID_R" ] && kill -9 "$PID_R" 2>/dev/null || true
    [ -n "$PID_A" ] && kill -9 "$PID_A" 2>/dev/null || true
    [ -n "$PID_B" ] && kill -9 "$PID_B" 2>/dev/null || true
}
trap cleanup EXIT

IPFS_PATH="$ROOT_R" "$CIPFS" init >/dev/null 2>&1 || fail "R init"
IPFS_PATH="$ROOT_A" "$KUBO" init >/dev/null 2>&1 || fail "A init"
IPFS_PATH="$ROOT_B" "$KUBO" init >/dev/null 2>&1 || fail "B init"

python3 - "$ROOT_R/config" <<'EOF' || fail "R config"
import json, sys
cfg = json.load(open(sys.argv[1]))
cfg["Bootstrap"] = []
cfg["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/4401"]
json.dump(cfg, open(sys.argv[1], "w"), indent=2)
EOF

R_ID=$(IPFS_PATH="$ROOT_R" "$CIPFS" id 2>/dev/null | awk '/^ID/{print $2; exit}')
[ -n "$R_ID" ] || fail "R peer id"

# A: listens on 4111 but ANNOUNCES 4222 (nothing there) so R's dial-back
# fails -> verdict private -> kubo dials the static relay and reserves.
# A keeps kubo's DEFAULT bootstrap list on purpose: the AutoNAT-private
# verdict needs ambient dial-back probes, and go-libp2p's ambient autonat
# only probes addrs that look public — which A learns as its observed addr
# from PUBLIC peers. With Bootstrap=[] the only peer is R (loopback
# observed addr -> no probe candidates -> no verdict -> no autorelay; this
# is exactly the deterministic CI failure we chased). With the default
# bootstrappers (reachable on CI, which already downloads kubo from the
# internet) A gets a public observed addr, dial-backs to it fail, verdict
# goes private, and autorelay reserves on R.
IPFS_PATH="$ROOT_A" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4111"]' >/dev/null || fail "A swarm"
IPFS_PATH="$ROOT_A" "$KUBO" config --json Addresses.Announce '["/ip4/127.0.0.1/tcp/4222"]' >/dev/null || fail "A announce"
IPFS_PATH="$ROOT_A" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5113 >/dev/null || fail "A api"
IPFS_PATH="$ROOT_A" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8193 >/dev/null || fail "A gateway"
IPFS_PATH="$ROOT_A" "$KUBO" config --json Swarm.RelayClient.Enabled true >/dev/null || fail "A relay client"
IPFS_PATH="$ROOT_A" "$KUBO" config --json Swarm.RelayClient.StaticRelays \
  "[\"/ip4/127.0.0.1/tcp/4401/p2p/$R_ID\"]" >/dev/null || fail "A static relay"

# B: plain kubo with a tcp listener.
IPFS_PATH="$ROOT_B" "$KUBO" config --json Bootstrap '[]' >/dev/null || fail "B bootstrap"
IPFS_PATH="$ROOT_B" "$KUBO" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/4114"]' >/dev/null || fail "B swarm"
IPFS_PATH="$ROOT_B" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5115 >/dev/null || fail "B api"
IPFS_PATH="$ROOT_B" "$KUBO" config Addresses.Gateway /ip4/127.0.0.1/tcp/8195 >/dev/null || fail "B gateway"

# Line-buffer daemon stdout where stdbuf exists (Linux CI): a crashing
# daemon otherwise takes its buffered log with it and the failure dumps
# come back empty (observed on the GH runner).
STDBUF=""
command -v stdbuf >/dev/null && STDBUF="stdbuf -oL -eL"
$STDBUF env IPFS_PATH="$ROOT_R" "$CIPFS" daemon >"$LOG_R" 2>&1 & PID_R=$!
GOLOG_LOG_LEVEL="error,autorelay=debug,autonat=debug" $STDBUF env IPFS_PATH="$ROOT_A" "$KUBO" daemon >"$LOG_A" 2>&1 & PID_A=$!
$STDBUF env IPFS_PATH="$ROOT_B" "$KUBO" daemon >"$LOG_B" 2>&1 & PID_B=$!

for i in $(seq 1 60); do grep -q "is ready on port" "$LOG_R" 2>/dev/null && break; sleep 0.5; done
for i in $(seq 1 30); do (echo >"/dev/tcp/127.0.0.1/4401") >/dev/null 2>&1 && break; sleep 0.5; done
(echo >"/dev/tcp/127.0.0.1/4401") >/dev/null 2>&1 || fail "R swarm port 4401 not listening"
echo "R log size after ready-wait: $(wc -c <"$LOG_R" 2>/dev/null || echo missing) bytes"
for i in $(seq 1 90); do
    A_ID=$(IPFS_PATH="$ROOT_A" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5113 2>/dev/null \
           | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])' 2>/dev/null || true)
    [ -n "$A_ID" ] && break
    sleep 0.5
done
[ -n "$A_ID" ] || fail "kubo A did not come up"
for i in $(seq 1 90); do
    B_ID=$(IPFS_PATH="$ROOT_B" "$KUBO" id --api=/ip4/127.0.0.1/tcp/5115 2>/dev/null \
           | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])' 2>/dev/null || true)
    [ -n "$B_ID" ] && break
    sleep 0.5
done
[ -n "$B_ID" ] || fail "kubo B did not come up"
echo "R: $R_ID"; echo "A: $A_ID"; echo "B: $B_ID"

echo "== Test 1: kubo A reserves on c-ipfs relay =="
# kubo only uses static relays after an AutoNAT private verdict, and the
# verdict needs a probe against a connected autonat server — so A must
# first connect to R (which advertises /libp2p/autonat/1.0.0).  With no
# listen addrs the dial-back fails and the verdict goes private, after
# which kubo dials the static relay and reserves.
IPFS_PATH="$ROOT_A" "$KUBO" swarm connect --timeout=30s --api=/ip4/127.0.0.1/tcp/5113 \
    "/ip4/127.0.0.1/tcp/4401/p2p/$R_ID" >/dev/null 2>&1 || fail "A could not connect to R"
echo "A connected to R; waiting for autonat verdict + reservation"
RESERVED=""
for i in $(seq 1 120); do
    if grep -q "RESERVE ok for $A_ID" "$LOG_R" 2>/dev/null; then RESERVED=1; break; fi
    sleep 1
done
[ -n "$RESERVED" ] || fail "A did not reserve on R (autonat verdict / static relay dial-back)"
echo "PASS: kubo A reserved via hop"

# R logging RESERVE ok only proves R accepted; kubo A must also PARSE the
# response and adopt the reservation.  A's autorelay logs "adding new relay"
# only after circuitv2.Reserve succeeds (a malformed/double-framed reserve
# response fails protobuf parsing and logs "failed to connect to relay"
# instead — even though R logged RESERVE ok).  NOTE: A's `ipfs id` cannot be
# used here because Addresses.Announce suppresses relay addrs.
echo "== Test 1b: kubo A adopts the reservation =="
ADOPTED=""
for i in $(seq 1 60); do
    if grep -q "adding new relay" "$LOG_A" 2>/dev/null; then ADOPTED=1; break; fi
    if grep -q "failed to connect to relay" "$LOG_A" 2>/dev/null; then break; fi
    sleep 1
done
[ -n "$ADOPTED" ] || fail "A did not adopt the reservation (reserve response not parsed?)"
echo "PASS: A adopted the reservation"

echo "== Test 2: kubo B dials A through the circuit =="
CIRC_ADDR="/ip4/127.0.0.1/tcp/4401/p2p/$R_ID/p2p-circuit/p2p/$A_ID"
CONNECT_OUT=$(IPFS_PATH="$ROOT_B" "$KUBO" swarm connect --timeout=30s --api=/ip4/127.0.0.1/tcp/5115 "$CIRC_ADDR" 2>&1) || fail "B circuit dial: $CONNECT_OUT"
sleep 2
PONG=$(IPFS_PATH="$ROOT_B" "$KUBO" ping --timeout=30s --api=/ip4/127.0.0.1/tcp/5115 -n 1 "$A_ID" 2>&1) || fail "B ping A: $PONG"
echo "$PONG" | grep -q "Pong" || fail "no pong from A: $PONG"
echo "$PONG" | head -2
echo "PASS: ping over the circuit relay"

cleanup
trap - EXIT
echo "ALL KUBO RELAY TESTS PASS"
