#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# test_ghpages_site.sh — exercise the #40 subcommands (ls / cat CID/path)
# against the REAL deployed c-ipfs site mirror (gh-pages repo.car).
#
# Modes:
#   ./test_ghpages_site.sh --car <file>   use a pre-downloaded repo.car
#   ./test_ghpages_site.sh                download manifest + repo.car (~533MB)
#   ./test_ghpages_site.sh --online       additionally cat via the public
#                                         network from node.gnostr.org (tolerant)
#
# Assertions:
#   1. dag import of the site root succeeds; `ls <root>` lists >1000 links
#      including README.md and .github
#   2. for manifest samples: `cat <root>/<path>` bytes re-add to the CID the
#      manifest recorded (content-addressed proof, no network needed after
#      the import)
#   3. (--online) `cat <root>/README.md` through a fresh daemon with no local
#      blocks resolves via bitswap from the public mirror (tolerant skip)
set -u

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT_DIR"
CIPFS=./main/ipfs
SITE=https://randymcmillan.github.io/c-ipfs
WORK=$(mktemp -d /tmp/ghpages_test.XXXXXX)
CAR=""
ONLINE=0
while [ $# -gt 0 ]; do
    case "$1" in
        --car) CAR="$2"; shift 2;;
        --online) ONLINE=1; shift;;
        *) echo "unknown arg $1"; exit 2;;
    esac
done
trap 'pkill -9 -f "IPFS_PATH=$WORK" 2>/dev/null; rm -rf "$WORK"' EXIT

fail() { echo "FAIL: $1"; exit 1; }
[ -x "$CIPFS" ] || fail "c-ipfs not built"

echo "== fetching site manifest =="
curl -sf -m 30 "$SITE/repo-manifest.json" -o "$WORK/manifest.json" || fail "manifest fetch"
ROOT=$(python3 -c "import json; print(json.load(open('$WORK/manifest.json'))['root'])")
echo "site root: $ROOT"

if [ -z "$CAR" ]; then
    echo "== downloading repo.car (~533MB) =="
    curl -sf -m 900 -o "$WORK/repo.car" "$SITE/repo.car" || fail "repo.car download"
    CAR="$WORK/repo.car"
fi

export IPFS_PATH="$WORK/repo"
$CIPFS init >/dev/null 2>&1 || fail "init"
python3 - "$IPFS_PATH/config" <<'EOF' || fail "config"
import json, sys
c = json.load(open(sys.argv[1]))
c["Bootstrap"] = []
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
json.dump(c, open(sys.argv[1], "w"), indent=1)
EOF

echo "== dag import =="
$CIPFS dag import "$CAR" > /dev/null 2>&1 || fail "dag import"
echo "PASS: site root imported"

echo "== ls <root> =="
LS=$($CIPFS ls "$ROOT" 2>/dev/null) || fail "ls root"
NLINKS=$(echo "$LS" | python3 -c "import sys,json; print(len(json.load(sys.stdin)['Objects'][0]['Links']))" 2>/dev/null)
[ "${NLINKS:-0}" -gt 1000 ] || fail "ls root: expected >1000 links, got ${NLINKS:-0}"
echo "$LS" | grep -q '"Name":"README.md"' || fail "ls root: README.md missing"
echo "$LS" | grep -q '"Name":".github"' || fail "ls root: .github missing"
echo "PASS: ls <root> ($NLINKS links, README.md + .github present)"

echo "== cat <root>/<path> vs manifest CIDs =="
python3 - "$WORK/manifest.json" > "$WORK/samples.txt" <<'EOF'
import json, sys
d = json.load(open(sys.argv[1]))
picks = [f for f in d["files"] if 100 < f["size"] < 5000 and "/" in f["path"]][:3]
picks += [f for f in d["files"] if f["path"] == "README.md"][:1]
for f in picks:
    print(f["path"], f["cid"])
EOF
[ -s "$WORK/samples.txt" ] || fail "no manifest samples"
SAMPLE_OK=0
while read -r path cid; do
    [ -n "$path" ] || continue
    $CIPFS cat "$ROOT/$path" > "$WORK/sample.bin" 2>/dev/null || fail "cat $path"
    GOT=$($CIPFS add "$WORK/sample.bin" 2>/dev/null | head -1 | awk '{print $2}')
    # the manifest CID is for the file at its original name; re-add under
    # the same basename so chunked CIDs match
    base=$(basename "$path")
    cp "$WORK/sample.bin" "$WORK/$base"
    GOT=$($CIPFS add "$WORK/$base" 2>/dev/null | awk -v b="$base" '$NF==b {print $2; exit}')
    GOT=${GOT:-$(($CIPFS add "$WORK/$base" 2>/dev/null | head -1 | awk '{print $2}'))}
    if [ "$GOT" = "$cid" ]; then
        SAMPLE_OK=$((SAMPLE_OK+1))
        echo "  ok: $path -> $cid"
    else
        echo "  MISMATCH: $path manifest=$cid got=$GOT"
    fi
done < "$WORK/samples.txt"
[ "$SAMPLE_OK" -ge 3 ] || fail "manifest CID assertions ($SAMPLE_OK/3+ passed)"
echo "PASS: cat <root>/<path> reproduces manifest CIDs ($SAMPLE_OK samples)"

if [ "$ONLINE" = "1" ]; then
    echo "== online: cat via public network (fresh repo, no local blocks) =="
    export IPFS_PATH="$WORK/online"
    $CIPFS init >/dev/null 2>&1
    python3 - "$IPFS_PATH/config" <<'EOF'
import json, sys
c = json.load(open(sys.argv[1]))
c["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/15161"
c["Addresses"]["Swarm"] = ["/ip4/127.0.0.1/tcp/15162"]
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
json.dump(c, open(sys.argv[1], "w"), indent=1)
EOF
    $CIPFS daemon > "$WORK/online.log" 2>&1 &
    sleep 4
    $CIPFS swarm connect /ip4/209.38.92.146/tcp/4001/p2p/QmYzn3xqNJgZAD4EfZDZnBb9Zor5Be3n71WkyzHtCoqcC8 >/dev/null 2>&1
    if timeout 60 $CIPFS cat "$ROOT/README.md" 2>/dev/null | head -1 | grep -q .; then
        echo "PASS: online cat resolved via the public mirror"
    else
        echo "SKIP: online cat (public network did not serve in time — tolerant)"
    fi
    pkill -9 -f "IPFS_PATH=$WORK/online" 2>/dev/null
fi

echo "ALL GHPAGES SUBCOMMAND TESTS PASS"
