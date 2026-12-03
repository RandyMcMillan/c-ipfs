#!/bin/bash
# Gate for `c-ipfs sync` (#44 phase 1): a watched folder's IPNS name must
# follow the tree across edits, published through the local daemon.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
CIPFS=./main/ipfs
WORK=$(mktemp -d /tmp/sync_gate.XXXXXX)
fail() { echo "FAIL: $1"; pkill -9 -f "IPFS_PATH=$WORK" 2>/dev/null; exit 1; }
trap 'pkill -9 -f "IPFS_PATH=$WORK" 2>/dev/null; rm -rf "$WORK"' EXIT

mkdir -p "$WORK/dir"
echo "version one" > "$WORK/dir/doc.txt"
IPFS_PATH=$WORK/repo $CIPFS init >/dev/null 2>&1 || fail init
python3 - "$WORK/repo/config" <<'EOF' || fail config
import json, sys
c = json.load(open(sys.argv[1]))
c["Bootstrap"] = []
c["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/15171"
c["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/15172"]
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
json.dump(c, open(sys.argv[1], "w"), indent=1)
EOF
IPFS_PATH=$WORK/repo $CIPFS daemon > "$WORK/daemon.log" 2>&1 &
sleep 4
IPFS_PATH=$WORK/repo $CIPFS sync --interval 1 "$WORK/dir" > "$WORK/sync.log" 2>&1 &
sleep 5

PEER=$(IPFS_PATH=$WORK/repo $CIPFS id 2>/dev/null | grep -m1 ID | awk '{print $2}')
[ -n "$PEER" ] || fail "no peer id"
R1=$(IPFS_PATH=$WORK/repo $CIPFS name resolve "$PEER" 2>/dev/null | grep -o '/ipfs/[A-Za-z0-9]*')
[ -n "$R1" ] || fail "no IPNS record after first sync"
echo "PASS: first publish ($R1)"

echo "version two" >> "$WORK/dir/doc.txt"
sleep 6
R2=$(IPFS_PATH=$WORK/repo $CIPFS name resolve "$PEER" 2>/dev/null | grep -o '/ipfs/[A-Za-z0-9]*')
[ -n "$R2" ] && [ "$R2" != "$R1" ] || fail "IPNS did not move ($R1 -> $R2)"
echo "PASS: IPNS followed the edit ($R2)"

# the published tree must round-trip: cat the doc through the new root
GOT=$(IPFS_PATH=$WORK/repo $CIPFS cat "${R2#/ipfs/}/doc.txt" 2>/dev/null | tail -1)
[ "$GOT" = "version two" ] || fail "cat through new root: '$GOT'"
echo "PASS: cat <new-root>/doc.txt round-trips"

grep -aq "published via daemon" "$WORK/sync.log" || fail "publish did not go through the daemon"
echo "ALL SYNC TESTS PASS"
