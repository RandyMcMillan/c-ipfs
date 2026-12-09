#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# nat-test.sh — one script for the two-machine NAT-traversal test
# (docs/TESTING_REAL_NAT.md, Topology 1). Run one role per terminal/machine:
#
#   ./scripts/nat-test.sh relay
#       Machine 1 (reachable addr): starts the Helia circuit relay.
#
#   ./scripts/nat-test.sh client <RELAY_HOST>
#       Machine 2 (the NAT'd node): pass just the relay machine's IP — the
#       relay's peer id is discovered over its HTTP API. Starts a c-ipfs
#       daemon that autorelays on the relay, then stays in the foreground.
#       Watch for the RESERVED banner.
#
#   ./scripts/nat-test.sh dial <RELAY_HOST>
#       Machine 1 (second terminal) or any third node: pass the relay IP
#       again — the reserved client is discovered over the relay API. The
#       default dialer is c-ipfs (native circuit-dial client), and the DCUtR
#       upgrade to a direct connection completes even on a plain IPv4 LAN.
#       Set KUBO=/path/to/kubo/ipfs for a kubo dialer instead (its holepunch
#       needs a public addr — add PUBLIC=1 on an IPv6 LAN; docs/INTEROP.md).
#
# Full multiaddrs are still accepted everywhere; stale nat-test processes
# holding our ports are killed automatically at startup.
#
# All state lives under /tmp/nat-test-* (wiped per run). Ports default to the
# 4711-4733 range (clear of IPFS Desktop and the other interop scripts);
# override with NAT_RELAY_PORT / NAT_CLIENT_PORT / NAT_DIALER_PORT.
set -euo pipefail

ROLE="${1:-}"
RELAY_PORT="${NAT_RELAY_PORT:-4711}"
CLIENT_PORT="${NAT_CLIENT_PORT:-4721}"
DIALER_PORT="${NAT_DIALER_PORT:-4731}"

cd "$(dirname "$0")/.."
CIPFS="${CIPFS:-./main/ipfs}"

die() { echo "ERROR: $1" >&2; exit 1; }

need_built() {
    [ -x "$CIPFS" ] || die "c-ipfs not built — run: make all"
}

lan_ip() {
    # Prefer the default-route interface (macOS), then common interfaces,
    # then Linux helpers.
    local IF
    IF=$(route -n get default 2>/dev/null | awk '/interface:/{print $2;exit}')
    [ -n "$IF" ] && ipconfig getifaddr "$IF" 2>/dev/null && return
    for IF in en0 en1 en2; do ipconfig getifaddr "$IF" 2>/dev/null && return; done
    ip -4 route get 1.1.1.1 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i=="src"){print $(i+1);exit}}' && return
    hostname -I 2>/dev/null | awk '{print $1}' && return
    echo 127.0.0.1
}

set_ports() { # repo api swarm gateway
    python3 - "$1/config" "$2" "$3" "$4" <<'EOF'
import json,sys
c=json.load(open(sys.argv[1])); c["Bootstrap"]=[]
c["Addresses"]["API"]="/ip4/127.0.0.1/tcp/"+sys.argv[2]
c["Addresses"]["Swarm"]=["/ip4/127.0.0.1/tcp/"+sys.argv[3]]
c["Addresses"]["Gateway"]="/ip4/127.0.0.1/tcp/"+sys.argv[4]
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
}

# Kill a leftover from a previous nat-test run holding one of our ports.
# Only touches processes named node (the helia relay) or ipfs (our daemons);
# anything else on the port is reported, not killed.
free_port() {
    local pid cmd
    pid=$(lsof -nP -iTCP:"$1" -sTCP:LISTEN -t 2>/dev/null | head -1 || true)
    [ -z "$pid" ] && return 0
    cmd=$(ps -p "$pid" -o comm= 2>/dev/null || true)
    case "$cmd" in
        *node*|*ipfs*)
            echo "killing stale $2 (pid $pid, $cmd) holding port $1"
            kill "$pid" 2>/dev/null || true
            sleep 1
            kill -9 "$pid" 2>/dev/null || true
            ;;
        *)
            die "port $1 is held by '$cmd' (pid $pid) — free it and retry";;
    esac
}

banner() {
    echo
    echo "================================================================"
    echo "  $1"
    shift
    for l in "$@"; do echo "  $l"; done
    echo "================================================================"
    echo
}

case "$ROLE" in
relay)
    # the relay role runs helia (node) only — no c-ipfs binary needed
    command -v node >/dev/null || die "node >= 22 required for the Helia relay"
    [ -d helia/node_modules ] || { echo "== installing helia deps =="; make helia; }
    # The relay's git endpoint (/git/repo) serves the source repo from a git
    # bundle; generate it when absent (gitignored, regenerable).
    if [ ! -f helia/repo.bundle ]; then
        echo "== creating helia/repo.bundle for the /git/repo endpoint =="
        git bundle create helia/repo.bundle --all >/dev/null 2>&1 || echo "WARN: bundle creation failed; /git/repo will 503"
    fi
    free_port $RELAY_PORT relay
    free_port $((RELAY_PORT+1)) relay-ws
    free_port $((RELAY_PORT+2)) relay-http
    IP=$(lan_ip)
    echo "== Helia relay starting (tcp:$RELAY_PORT) =="
    echo "   On the other machine run:"
    echo "       ./scripts/nat-test.sh client $IP"
    echo   # peer id is discovered via http://$IP:$((RELAY_PORT+2))/api/relay
    echo
    NO_BOOTSTRAP=1 LIBP2P_TCP_PORT=$RELAY_PORT LIBP2P_WS_PORT=$((RELAY_PORT+1)) \
        PORT=$((RELAY_PORT+2)) exec node helia/server.js
    ;;

client)
    RELAY_ADDR="${2:-}"
    [ -n "$RELAY_ADDR" ] || die "usage: $0 client <RELAY_HOST or RELAY_ADDR>"
    case "$RELAY_ADDR" in
        */ws/*|*/ws)
            die "that is the WebSocket addr (for the browser page) — just pass the relay machine's IP instead, e.g. $0 client 192.168.1.75";;
        /ip4/*)
            : ;;  # full multiaddr given
        *)
            # Bare host: discover the relay's peer id from its HTTP API.
            HOST="$RELAY_ADDR"
            API="http://$HOST:$((RELAY_PORT+2))/api/relay"
            echo "discovering relay peer id via $API ..."
            H_ID=""
            for i in $(seq 1 30); do
                H_ID=$(curl -s "$API" 2>/dev/null | python3 -c 'import sys,json;print(json.load(sys.stdin)["peerId"])' 2>/dev/null || true)
                [ -n "$H_ID" ] && break
                sleep 1
            done
            [ -n "$H_ID" ] || die "cannot reach the relay API at $API — is 'make nat-test ROLE=relay' running on $HOST?"
            RELAY_ADDR="/ip4/$HOST/tcp/$RELAY_PORT/p2p/$H_ID"
            echo "discovered: $RELAY_ADDR";;
    esac
    need_built
    free_port $CLIENT_PORT client-api
    free_port $((CLIENT_PORT+1)) client-swarm
    free_port $((CLIENT_PORT+2)) client-gateway
    REPO=/tmp/nat-test-client
    rm -rf "$REPO"
    IPFS_PATH=$REPO $CIPFS init >/dev/null 2>&1 || die "init failed"
    set_ports "$REPO" $CLIENT_PORT $((CLIENT_PORT+1)) $((CLIENT_PORT+2))
    python3 - "$REPO/config" "$RELAY_ADDR" <<'EOF'
import json,sys
c=json.load(open(sys.argv[1]))
c.setdefault("Swarm",{})["RelayClient"]={"Enabled":True,"StaticRelays":[sys.argv[2]]}
json.dump(c,open(sys.argv[1],"w"),indent=2)
EOF
    A_ID=$(IPFS_PATH=$REPO $CIPFS id 2>/dev/null | awk '/^ID/{print $2;exit}')
    RELAY_HOST=$(echo "$RELAY_ADDR" | awk -F/ '{print $3}')
    echo "== c-ipfs autorelay client =="
    echo "   peer id:      $A_ID"
    echo "   CIRCUIT_ADDR: $RELAY_ADDR/p2p-circuit/p2p/$A_ID"
    echo "   On the relay machine run:"
    echo "       ./scripts/nat-test.sh dial $RELAY_HOST"
    echo
    echo "   watching for the banners below (RESERVED / direct connection)"
    echo
    # Pipe the daemon through a watcher that raises a banner at the key
    # milestones, so they are findable in the protocol chatter.
    IPFS_PATH=$REPO DEBUG_relay=true DEBUG_dcutr=true $CIPFS daemon 2>&1 |
    while IFS= read -r line; do
        printf '%s\n' "$line"
        case "$line" in
            *"autorelay: RESERVED on "*)
                banner "RESERVED — this node is reachable through the relay" \
                       "CIRCUIT_ADDR: $RELAY_ADDR/p2p-circuit/p2p/$A_ID" \
                       "dial it with: ./scripts/nat-test.sh dial $RELAY_HOST" ;;
            *"hole punch: direct connection"*)
                banner "DCUtR SUCCESS — direct connection established (see line above)" ;;
            *autorelay*failed*|*"did not reserve"*)
                banner "RESERVE FAILED — see relay ERROR lines above" ;;
        esac
    done
    ;;

dial)
    CIRCUIT_ADDR="${2:-}"
    [ -n "$CIRCUIT_ADDR" ] || die "usage: $0 dial <RELAY_HOST or CIRCUIT_ADDR>"
    case "$CIRCUIT_ADDR" in
        */ws/*|*/ws)
            die "that circuit addr goes over the WebSocket listener — just pass the relay machine's IP instead";;
        /ip4/*)
            : ;;  # full circuit addr given
        *)
            # Bare host: discover the relay id and the reserved client via the API.
            HOST="$CIRCUIT_ADDR"
            API="http://$HOST:$((RELAY_PORT+2))/api/relay"
            echo "waiting for a client to reserve on $API ..."
            H_ID=""; TARGET_ID=""
            for i in $(seq 1 60); do
                J=$(curl -s "$API" 2>/dev/null || true)
                H_ID=$(echo "$J" | python3 -c 'import sys,json;print(json.load(sys.stdin)["peerId"])' 2>/dev/null || true)
                TARGET_ID=$(echo "$J" | python3 -c 'import sys,json
d=json.load(sys.stdin)
c=[p for p in d.get("clients") or [] if p]
if c:
    print(c[0])  # server-sorted newest-first
else:
    ps=[p for p in d.get("peers") or [] if p]
    q=[p for p in ps if p.startswith("Qm")]
    # old servers: peers is connection-insertion order — newest is LAST
    print((q or ps or [""])[-1])' 2>/dev/null || true)
                [ -n "$H_ID" ] && [ -n "$TARGET_ID" ] && break
                sleep 1
            done
            [ -n "$H_ID" ] || die "cannot reach the relay API at $API"
            [ -n "$TARGET_ID" ] || die "no client reserved on the relay yet — start the client role first"
            CIRCUIT_ADDR="/ip4/$HOST/tcp/$RELAY_PORT/p2p/$H_ID/p2p-circuit/p2p/$TARGET_ID"
            echo "discovered: $CIRCUIT_ADDR";;
    esac
    TARGET_ID="${CIRCUIT_ADDR##*/p2p/}"
    # Default dialer is c-ipfs (native circuit-dial client): no public-addr
    # gate, so the DCUtR upgrade completes even on a plain IPv4 LAN.
    # Set KUBO=/path/to/kubo/ipfs to use kubo as the dialer instead (its
    # holepunch needs a public addr — PUBLIC=1 on an IPv6 LAN).
    KUBO_BIN="${KUBO:-}"
    if [ -z "$KUBO_BIN" ]; then
        need_built
        REPO=/tmp/nat-test-dialer
        rm -rf "$REPO"
        IPFS_PATH=$REPO $CIPFS init >/dev/null 2>&1 || die "init failed"
        set_ports "$REPO" $((DIALER_PORT+1)) $DIALER_PORT $((DIALER_PORT+2))
        LOG=$REPO/daemon.log
        IPFS_PATH=$REPO DEBUG_relay=true DEBUG_dcutr=true $CIPFS daemon >"$LOG" 2>&1 &
        DPID=$!
        trap 'kill -9 $DPID 2>/dev/null || true' EXIT
        for i in $(seq 1 60); do grep -q "is ready on port" "$LOG" 2>/dev/null && break; sleep 0.5; done
        echo "== c-ipfs circuit-dial: $CIRCUIT_ADDR =="
        IPFS_PATH=$REPO $CIPFS swarm connect "$CIRCUIT_ADDR" || die "swarm connect failed"
        echo "connected through the relay. watching for the DCUtR upgrade..."
        for i in $(seq 1 30); do
            if grep -aq "hole punch: direct connection" "$LOG" 2>/dev/null; then
                echo
                banner "UPGRADED TO DIRECT (c-ipfs <-> c-ipfs DCUtR)"
                grep -a "hole punch: direct connection" "$LOG" | head -1
                exit 0
            fi
            sleep 1
        done
        echo "still relayed after 30s (peer may not speak DCUtR)."
        grep -a "dcutr" "$LOG" | tail -5 || true
        exit 0
    fi
    [ -x "$KUBO_BIN" ] || die "KUBO=$KUBO_BIN is not executable"
    free_port $DIALER_PORT dialer-swarm
    free_port $((DIALER_PORT+1)) dialer-api
    free_port $((DIALER_PORT+2)) dialer-gateway
    REPO=/tmp/nat-test-dialer
    rm -rf "$REPO"
    IPFS_PATH=$REPO "$KUBO_BIN" init >/dev/null 2>&1 || die "kubo init failed"
    IPFS_PATH=$REPO "$KUBO_BIN" config --json Bootstrap '[]' >/dev/null
    if [ "${PUBLIC:-0}" = "1" ]; then
        # PUBLIC=1: give kubo real listeners (v4 any + v6 any). With a
        # globally-routable IPv6 the holepunch gate (manet.IsPublicAddr)
        # passes, /libp2p/dcutr registers, and the DCUtR upgrade can
        # actually complete — no VPS/tunnel needed on an IPv6 LAN.
        IPFS_PATH=$REPO "$KUBO_BIN" config --json Addresses.Swarm '["/ip4/0.0.0.0/tcp/'$DIALER_PORT'","/ip6/::/tcp/'$DIALER_PORT'"]' >/dev/null
    else
        IPFS_PATH=$REPO "$KUBO_BIN" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/'$DIALER_PORT'"]' >/dev/null
    fi
    IPFS_PATH=$REPO "$KUBO_BIN" config Addresses.API /ip4/127.0.0.1/tcp/$((DIALER_PORT+1)) >/dev/null
    IPFS_PATH=$REPO "$KUBO_BIN" config Addresses.Gateway /ip4/127.0.0.1/tcp/$((DIALER_PORT+2)) >/dev/null
    LOG=$REPO/daemon.log
    GOLOG_LOG_LEVEL="error,holepunch=debug" IPFS_PATH=$REPO "$KUBO_BIN" daemon >"$LOG" 2>&1 &
    DPID=$!
    trap 'kill -9 $DPID 2>/dev/null || true' EXIT
    for i in $(seq 1 90); do
        IPFS_PATH=$REPO "$KUBO_BIN" id --api=/ip4/127.0.0.1/tcp/$((DIALER_PORT+1)) >/dev/null 2>&1 && break
        sleep 0.5
    done
    echo "== dialing $CIRCUIT_ADDR =="
    IPFS_PATH=$REPO "$KUBO_BIN" swarm connect --api=/ip4/127.0.0.1/tcp/$((DIALER_PORT+1)) "$CIRCUIT_ADDR" \
        || die "swarm connect failed"
    if [ "${PUBLIC:-0}" = "1" ]; then
        echo "connected (relayed). watching for the DCUtR upgrade (PUBLIC=1: kubo has real listeners)..."
    else
        echo "connected (relayed). watching for a direct upgrade (needs a public addr — try PUBLIC=1 on an IPv6 LAN)..."
    fi
    for i in $(seq 1 30); do
        PEERS=$(IPFS_PATH=$REPO "$KUBO_BIN" swarm peers --api=/ip4/127.0.0.1/tcp/$((DIALER_PORT+1)) 2>/dev/null || true)
        if echo "$PEERS" | grep "$TARGET_ID" | grep -qv "p2p-circuit"; then
            echo
            echo "UPGRADED TO DIRECT:"
            echo "$PEERS" | grep "$TARGET_ID"
            exit 0
        fi
        sleep 1
    done
    echo
    if [ "${PUBLIC:-0}" = "1" ]; then
        echo "still relayed after 30s despite PUBLIC=1 — check kubo's addrs (needs a GLOBAL v6, not ULA) and the client log for dcutr lines."
    else
        echo "still relayed after 30s (expected without a public addr — rerun with PUBLIC=1 on an IPv6 LAN)."
    fi
    echo "verifying the relayed path with ping:"
    IPFS_PATH=$REPO "$KUBO_BIN" ping --api=/ip4/127.0.0.1/tcp/$((DIALER_PORT+1)) -n 3 "$TARGET_ID" \
        && echo "RELAYED PATH OK (ping through the circuit works)" \
        || die "ping through the circuit failed (stale reservation? restart the client)"
    ;;

*)
    sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'
    [ -z "$ROLE" ] && exit 0
    exit 1
    ;;
esac
