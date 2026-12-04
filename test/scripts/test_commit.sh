#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Gate: #44 phase 2 — versioned commit DAG (commit / log / checkout).
#   1. commit prints a canonical dag-cbor CID (bafyrei…)
#   2. unchanged tree -> "nothing to commit" (no new commit)
#   3. edit -> second commit; log walks newest-first and stops at the root
#   4. checkout <c2> recreates the tree incl. subdirectories
#   5. checkout <c1> recreates the OLD content (no subdir)
#   6. the commit node is a readable dag-cbor block (block get | dag-cbor fields)
#   7. state file carries last_root + last_commit
set -e
cd "$(dirname "$0")/../.."
CIPFS=./main/ipfs
REPO=/tmp/commit-gate-repo
DIR=/tmp/commit-gate-dir
OUT=/tmp/commit-gate-out
OUT1=/tmp/commit-gate-out1
cleanup() { rm -rf "$REPO" "$DIR" "$OUT" "$OUT1"; }
trap cleanup EXIT
fail() { echo "FAIL: $1"; exit 1; }

rm -rf "$REPO" "$DIR" "$OUT" "$OUT1"
mkdir -p "$DIR"
echo "version one" > "$DIR/doc.txt"
IPFS_PATH=$REPO $CIPFS init > /dev/null
# no daemon on this port — everything runs offline
sed -i '' 's|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/5091|' "$REPO/config" 2>/dev/null || \
    sed -i "s|/ip4/127.0.0.1/tcp/5001|/ip4/127.0.0.1/tcp/5091|" "$REPO/config"

C1=$(IPFS_PATH=$REPO $CIPFS commit "$DIR" -m "first snapshot" | grep '^bafy' | head -1)
echo "$C1" | grep -q '^bafyrei' || fail "commit cid not canonical dag-cbor ($C1)"
echo "PASS: commit 1 ($C1)"

NOOP=$(IPFS_PATH=$REPO $CIPFS commit "$DIR" -m "noop")
echo "$NOOP" | grep -q "nothing to commit" || fail "unchanged tree committed again"
echo "PASS: unchanged tree is a noop"

echo "version two" > "$DIR/doc.txt"
mkdir "$DIR/sub"
echo "nested" > "$DIR/sub/n.txt"
C2=$(IPFS_PATH=$REPO $CIPFS commit "$DIR" -m "v2 with subdir" | grep '^bafy' | head -1)
[ -n "$C2" ] && [ "$C2" != "$C1" ] || fail "second commit missing/same"
echo "PASS: commit 2 ($C2)"

LOG=$(IPFS_PATH=$REPO $CIPFS log "$DIR")
echo "$LOG" | head -1 | grep -q "$C2" || fail "log newest-first ($LOG)"
echo "$LOG" | tail -1 | grep -q "$C1" || fail "log does not reach the root commit"
[ "$(echo "$LOG" | wc -l | tr -d ' ')" = 2 ] || fail "log length != 2"
echo "$LOG" | grep -q "v2 with subdir" || fail "log missing message"
echo "PASS: log walks the chain newest-first"

IPFS_PATH=$REPO $CIPFS checkout "$C2" "$OUT" > /dev/null || fail "checkout c2"
[ "$(cat "$OUT/doc.txt")" = "version two" ] || fail "c2 doc.txt content"
[ "$(cat "$OUT/sub/n.txt")" = "nested" ] || fail "c2 subdir content"
echo "PASS: checkout c2 recreates the tree (incl. subdir)"

IPFS_PATH=$REPO $CIPFS checkout "$C1" "$OUT1" > /dev/null || fail "checkout c1"
[ "$(cat "$OUT1/doc.txt")" = "version one" ] || fail "c1 doc.txt content"
[ ! -e "$OUT1/sub" ] || fail "c1 must not contain sub/"
echo "PASS: checkout c1 recreates the old tree"

HEX=$(IPFS_PATH=$REPO $CIPFS block get "$C2" 2>/dev/null | od -An -tx1 | tr -d ' \n')
echo "$HEX" | grep -q "6474726565" || fail "commit block missing tree key"       # "tree"
echo "$HEX" | grep -q "6d657373616765" || fail "commit block missing message key" # "message"
echo "$HEX" | grep -q "7632207769746820737562646972" || fail "commit block missing message value" # "v2 with subdir"
echo "PASS: commit node is a readable dag-cbor block"

STATE=$(cat "$REPO"/sync/*.json)
echo "$STATE" | grep -q "\"last_commit\":\"$C2\"" || fail "state last_commit ($STATE)"
echo "$STATE" | grep -q '"last_root":"Qm' || fail "state last_root"
echo "PASS: sync state carries last_root + last_commit"

# --- #44 phase 3: quota'd version cache -----------------------------------
# 5 more commits with --keep 3: the versions file holds exactly 3 entries,
# and pin/ls shows the 3 newest trees pinned with the older ones unpinned.
TREES=""
for i in 1 2 3 4 5; do
    echo "quota-$i" > "$DIR/doc.txt"
    OUT=$(IPFS_PATH=$REPO $CIPFS commit "$DIR" -m "quota $i" --keep 3)
    T=$(echo "$OUT" | grep '^commit:' | awk '{print $5}')
    [ -n "$T" ] || fail "quota commit $i (no tree in output: $OUT)"
    TREES="$TREES $T"
done
VFILE=$(ls "$REPO"/sync/*.versions 2>/dev/null | head -1)
[ -n "$VFILE" ] || fail "no .versions file"
[ "$(wc -l < "$VFILE" | tr -d ' ')" = 3 ] || fail "versions file has $(wc -l < "$VFILE" | tr -d ' ') lines, want 3"
echo "PASS: versions file holds exactly --keep 3 entries"

# pin/ls via a short-lived daemon on the gate repo
IPFS_PATH=$REPO $CIPFS daemon > /tmp/commit_gate_daemon.log 2>&1 &
DPID=$!
for i in $(seq 1 20); do
    curl -s -m 1 -X POST http://127.0.0.1:5091/api/v0/version > /dev/null 2>&1 && break
    sleep 1
done
PINS=$(curl -s -m 5 -X POST http://127.0.0.1:5091/api/v0/pin/ls)
kill $DPID 2>/dev/null; DPID=""
KEPT=$(echo "$TREES" | tr ' ' '\n' | tail -3)
DROPPED=$(echo "$TREES" | tr ' ' '\n' | head -2)
for t in $KEPT; do
    echo "$PINS" | grep -q "$t" || fail "kept tree $t not pinned"
done
for t in $DROPPED; do
    echo "$PINS" | grep -q "$t" && fail "dropped tree $t still pinned"
done
echo "PASS: quota keeps the 3 newest trees pinned, older unpinned"

echo "ALL COMMIT TESTS PASS"
