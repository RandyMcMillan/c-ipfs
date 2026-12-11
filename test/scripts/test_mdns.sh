#!/bin/bash
# mDNS LAN discovery e2e (#30).
#
# Part 1 (gate): two c-ipfs daemons, empty bootstrap, Discovery.MDNS.Enabled
# (the kubo-compatible default) — they must discover and connect with zero
# configuration.
#
# Part 2 (kubo interop, runs when a kubo binary is available): a kubo daemon
# (mDNS on by default) and a c-ipfs daemon discover each other on loopback
# multicast.
#
# Usage: test/scripts/test_mdns.sh [c-ipfs-binary] [kubo-binary]
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
KUBO="${2:-/Users/Shared/github/kubo/cmd/ipfs/ipfs}"

[ -x "$CIPFS" ] || { echo "SKIP: c-ipfs binary $CIPFS not found"; exit 0; }

RA=$(mktemp -d /tmp/mdnsa.XXXXXX)
RB=$(mktemp -d /tmp/mdnsb.XXXXXX)
RK=$(mktemp -d /tmp/mdnsk.XXXXXX)
PIDS=""
fail() { echo "FAIL: $1" >&2; exit 1; }
cleanup() { for p in $PIDS; do kill -9 "$p" 2>/dev/null || true; done; }
trap cleanup EXIT

setup_cipfs() { # repo, swarm_port, api_port
    local repo="$1" sport="$2" api="$3"
    IPFS_PATH="$repo" "$CIPFS" init >/dev/null 2>&1 || fail "init $repo"
    python3 - "$repo" "$sport" "$api" <<'PYEOF'
import json, sys
repo, sport, api = sys.argv[1], sys.argv[2], sys.argv[3]
p = repo + '/config'
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/' + api
c['Addresses']['Swarm'] = ['/ip4/0.0.0.0/tcp/' + sport]
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = True
json.dump(c, open(p, 'w'), indent=2)
PYEOF
}

wait_for_log() { # file, pattern, seconds
    local f="$1" pat="$2" secs="$3" i
    for i in $(seq 1 "$secs"); do
        grep -q "$pat" "$f" 2>/dev/null && return 0
        sleep 1
    done
    return 1
}

echo "== Part 1: c-ipfs <-> c-ipfs zero-config discovery =="
setup_cipfs "$RA" 4781 5781
setup_cipfs "$RB" 4782 5782
IPFS_PATH="$RA" "$CIPFS" daemon > "$RA/daemon.log" 2>&1 & PIDS="$PIDS $!"
IPFS_PATH="$RB" "$CIPFS" daemon > "$RB/daemon.log" 2>&1 & PIDS="$PIDS $!"
A_ID=""
for i in $(seq 1 10); do
    A_ID=$(grep -m1 "Daemon for" "$RA/daemon.log" 2>/dev/null | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/') && [ -n "$A_ID" ] && break
    sleep 1
done
[ -n "$A_ID" ] || fail "A daemon did not start"
B_ID=""
for i in $(seq 1 10); do
    B_ID=$(grep -m1 "Daemon for" "$RB/daemon.log" 2>/dev/null | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/') && [ -n "$B_ID" ] && break
    sleep 1
done
[ -n "$B_ID" ] || fail "B daemon did not start"
echo "A: $A_ID"
echo "B: $B_ID"

if wait_for_log "$RA/daemon.log" "connected to LAN peer" 20 || wait_for_log "$RB/daemon.log" "connected to LAN peer" 5; then
    echo "PASS: daemons discovered and connected via mDNS (zero config)"
else
    echo "--- A log tail:"; tail -5 "$RA/daemon.log"
    echo "--- B log tail:"; tail -5 "$RB/daemon.log"
    # GitHub-hosted macOS runners have no multicast route (sendto 224.0.0.251
    # fails with EHOSTUNREACH). Skip only when multicast itself is unroutable;
    # on any multicast-capable host the discovery gate above stays strict.
    if grep -q "query send failed: No route to host" "$RA/daemon.log" "$RB/daemon.log" 2>/dev/null; then
        echo "SKIP: host has no multicast route (mDNS sendto returned EHOSTUNREACH)"
        exit 0
    fi
    fail "no mDNS discovery within 20s"
fi
for p in $PIDS; do kill -9 "$p" 2>/dev/null || true; done; PIDS=""

if [ -x "$KUBO" ]; then
    echo "== Part 2: c-ipfs <-> kubo discovery =="
    IPFS_PATH="$RK" "$KUBO" init >/dev/null 2>&1 || fail "kubo init"
    # keep kubo's defaults (mDNS on) but move its API off 5001 and silence bootstrap
    IPFS_PATH="$RK" "$KUBO" config Addresses.API /ip4/127.0.0.1/tcp/5783
    IPFS_PATH="$RK" "$KUBO" config --json Bootstrap '[]'
    IPFS_PATH="$RK" "$KUBO" daemon > "$RK/daemon.log" 2>&1 & PIDS="$PIDS $!"
    sleep 6
    K_ID=$(IPFS_PATH="$RK" "$KUBO" id 2>/dev/null | python3 -c "import json,sys; print(json.load(sys.stdin)['ID'])" 2>/dev/null || true)
    [ -n "$K_ID" ] || fail "kubo id"
    echo "kubo: $K_ID"

    RC2=$(mktemp -d /tmp/mdnsc.XXXXXX)
    setup_cipfs "$RC2" 4783 5784
    IPFS_PATH="$RC2" "$CIPFS" daemon > "$RC2/daemon.log" 2>&1 & PIDS="$PIDS $!"

    FOUND=0
    for i in $(seq 1 30); do
        if grep -q "$K_ID" "$RC2/daemon.log" 2>/dev/null; then FOUND=1; break; fi
        if IPFS_PATH="$RK" "$KUBO" swarm peers 2>/dev/null | grep -q "$(grep -m1 'Daemon for' "$RC2/daemon.log" 2>/dev/null | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/')"; then FOUND=1; break; fi
        sleep 1
    done
    if [ "$FOUND" = "1" ]; then
        echo "PASS: c-ipfs and kubo discovered each other via mDNS"
    else
        echo "--- c-ipfs log tail:"; tail -5 "$RC2/daemon.log"
        fail "kubo <-> c-ipfs mDNS discovery did not happen within 30s"
    fi
else
    echo "SKIP: kubo binary $KUBO not found (part 2)"
fi

echo "ALL MDNS TESTS PASS"
