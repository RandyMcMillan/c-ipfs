#!/bin/bash
# nat-test.sh — one script for the two-machine NAT-traversal test
# (docs/TESTING_REAL_NAT.md, Topology 1). Run one role per terminal/machine:
#
#   ./scripts/nat-test.sh relay
#       Machine 1 (reachable addr): starts the Helia circuit relay and prints
#       RELAY_ADDR to copy to the other machine.
#
#   ./scripts/nat-test.sh client <RELAY_ADDR>
#       Machine 2 (the NAT'd node): starts a c-ipfs daemon that autorelays on
#       the relay; prints its peer id and the CIRCUIT_ADDR for the dialer,
#       then stays in the foreground. Watch for:
#         autorelay: RESERVED on <relay-id>
#         dcutr: CONNECT from <peer> ...
#         dcutr: hole punch: direct connection to <peer> established
#
#   KUBO=/path/to/kubo/ipfs ./scripts/nat-test.sh dial <CIRCUIT_ADDR>
#       Machine 1 (second terminal) or any third node: starts a kubo dialer,
#       connects to the client through the relay circuit, watches for the
#       DCUtR upgrade to a direct connection, and falls back to verifying the
#       relayed path with ping. The dialer must be kubo for now — c-ipfs has
#       no circuit-dial (hop CONNECT) client yet (PROTOCOL_GAPS #13); note
#       kubo only hole-punches when it has a public address (docs/INTEROP.md).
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
CIPFS=./main/ipfs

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
    need_built
    command -v node >/dev/null || die "node >= 22 required for the Helia relay"
    [ -d helia/node_modules ] || { echo "== installing helia deps =="; make helia; }
    IP=$(lan_ip)
    echo "== Helia relay starting (tcp:$RELAY_PORT) =="
    echo "   On the other machine run:"
    echo "   ./scripts/nat-test.sh client /ip4/$IP/tcp/$RELAY_PORT/p2p/<ID-printed-below>"
    echo
    NO_BOOTSTRAP=1 LIBP2P_TCP_PORT=$RELAY_PORT LIBP2P_WS_PORT=$((RELAY_PORT+1)) \
        PORT=$((RELAY_PORT+2)) exec node helia/server.js
    ;;

client)
    RELAY_ADDR="${2:-}"
    [ -n "$RELAY_ADDR" ] || die "usage: $0 client <RELAY_ADDR>   (printed by the relay role)"
    case "$RELAY_ADDR" in
        */ws/*|*/ws)
            die "that is the WebSocket addr (for the browser page) — use the plain TCP one: same peer id, port $RELAY_PORT, no /ws (e.g. /ip4/<ip>/tcp/$RELAY_PORT/p2p/<ID>)";;
    esac
    need_built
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
    echo "== c-ipfs autorelay client =="
    echo "   peer id:      $A_ID"
    echo "   CIRCUIT_ADDR: $RELAY_ADDR/p2p-circuit/p2p/$A_ID"
    echo "   On the relay machine run:"
    echo "   ./scripts/nat-test.sh dial $RELAY_ADDR/p2p-circuit/p2p/$A_ID"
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
                       "dial it with: ./scripts/nat-test.sh dial $RELAY_ADDR/p2p-circuit/p2p/$A_ID" ;;
            *"hole punch: direct connection"*)
                banner "DCUtR SUCCESS — direct connection established (see line above)" ;;
            *autorelay*failed*|*"did not reserve"*)
                banner "RESERVE FAILED — see relay ERROR lines above" ;;
        esac
    done
    ;;

dial)
    CIRCUIT_ADDR="${2:-}"
    [ -n "$CIRCUIT_ADDR" ] || die "usage: $0 dial <CIRCUIT_ADDR>   (printed by the client role)"
    case "$CIRCUIT_ADDR" in
        */ws/*|*/ws)
            die "that circuit addr goes over the WebSocket listener — rebuild it from the client's TCP relay addr (no /ws)";;
    esac
    TARGET_ID="${CIRCUIT_ADDR##*/p2p/}"
    # c-ipfs cannot yet DIAL through a circuit (no hop CONNECT client — see
    # PROTOCOL_GAPS #13); the dialer must be kubo. Note: on a LAN kubo will
    # not run DCUtR (it registers /libp2p/dcutr only with a public addr —
    # docs/INTEROP.md), so expect a working RELAYED connection + ping; the
    # direct upgrade needs kubo on a public addr (Topology 2).
    KUBO_BIN="${KUBO:-}"
    [ -n "$KUBO_BIN" ] && [ -x "$KUBO_BIN" ] || die "set KUBO=/path/to/kubo/ipfs (c-ipfs circuit-dial client not implemented yet)"
    REPO=/tmp/nat-test-dialer
    rm -rf "$REPO"
    IPFS_PATH=$REPO "$KUBO_BIN" init >/dev/null 2>&1 || die "kubo init failed"
    IPFS_PATH=$REPO "$KUBO_BIN" config --json Bootstrap '[]' >/dev/null
    IPFS_PATH=$REPO "$KUBO_BIN" config --json Addresses.Swarm '["/ip4/127.0.0.1/tcp/'$DIALER_PORT'"]' >/dev/null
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
    echo "connected (relayed). watching for a direct upgrade (needs kubo on a public addr)..."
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
    echo "still relayed after 30s (expected on a LAN — kubo holepunch needs a public addr)."
    echo "verifying the relayed path with ping:"
    IPFS_PATH=$REPO "$KUBO_BIN" ping --api=/ip4/127.0.0.1/tcp/$((DIALER_PORT+1)) -n 3 "$TARGET_ID" \
        && echo "RELAYED PATH OK (ping through the circuit works)"
    ;;

*)
    sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
    ;;
esac
