#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# Public CAR ingest e2e: download the gh-pages deployment's repo.car over
# plain HTTPS, import it with c-ipfs `dag import`, then verify a sample of
# manifest CIDs resolve locally and byte-match the published sizes.
#
# This is the offline-import twin of test_public_fetch.sh (which exercises
# the live DHT/bitswap path). Together they prove the deployed content is
# retrievable BOTH from the public network and from the published CAR.
#
# repo.car is large (hundreds of MB) — this test is meant for the
# dispatch-only CI job or explicit local runs.
#
# Usage: test/scripts/test_public_car.sh [c-ipfs-binary]
#   CAR_URL / MANIFEST_URL / SAMPLE env override the defaults.
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
MANIFEST_URL="${MANIFEST_URL:-https://randymcmillan.github.io/c-ipfs/repo-manifest.json}"
CAR_URL="${CAR_URL:-https://randymcmillan.github.io/c-ipfs/repo.car}"
SAMPLE="${SAMPLE:-25}"

ROOT_C=$(mktemp -d /tmp/pubcar.XXXXXX)
WORK=$(mktemp -d /tmp/pubcarw.XXXXXX)
trap 'rm -rf "$ROOT_C" "$WORK"' EXIT

fail() { echo "FAIL: $1" >&2; exit 1; }

command -v curl >/dev/null || fail "curl not found"
command -v python3 >/dev/null || fail "python3 not found"
[ -x "$CIPFS" ] || fail "c-ipfs binary $CIPFS not found"

echo "== fetching manifest =="
curl -fsSL --connect-timeout 15 "$MANIFEST_URL" -o "$WORK/manifest.json" || fail "manifest fetch"

echo "== fetching $CAR_URL (this is the big one) =="
curl -fsSL --connect-timeout 30 --retry 2 "$CAR_URL" -o "$WORK/repo.car" || fail "repo.car fetch"
CAR_SIZE=$(stat -f%z "$WORK/repo.car" 2>/dev/null || stat -c%s "$WORK/repo.car")
echo "   downloaded $CAR_SIZE bytes"

echo "== c-ipfs init + dag import =="
IPFS_PATH="$ROOT_C" "$CIPFS" init >/dev/null 2>&1 || fail "init"
IPFS_PATH="$ROOT_C" "$CIPFS" dag import "$WORK/repo.car" > "$WORK/import.log" 2>&1 || fail "dag import (see log tail: $(tail -2 "$WORK/import.log"))"
tail -2 "$WORK/import.log"

echo "== verifying a $SAMPLE-entry sample of manifest CIDs =="
python3 - "$WORK/manifest.json" "$SAMPLE" > "$WORK/sample.txt" <<'PYEOF'
import json, random, sys
m = json.load(open(sys.argv[1]))
ok = [e for e in m["files"] if e["size"] > 0 and not e["path"].startswith(".") and "/." not in e["path"]]
random.seed(42)  # deterministic sample
for e in random.sample(ok, min(int(sys.argv[2]), len(ok))):
    print(e["cid"], e["size"], e["path"])
PYEOF

CHECKED=0
while read -r cid size path; do
    IPFS_PATH="$ROOT_C" "$CIPFS" cat "$cid" 2>/dev/null > "$WORK/out.bin" || fail "cat $cid ($path)"
    GOT=$(stat -f%z "$WORK/out.bin" 2>/dev/null || stat -c%s "$WORK/out.bin")
    [ "$GOT" = "$size" ] || fail "size mismatch for $path ($cid): manifest $size, cat $GOT"
    CHECKED=$((CHECKED+1))
done < "$WORK/sample.txt"
echo "   $CHECKED/$CHECKED sampled CIDs resolve with matching sizes"

# the site root must resolve too (dir node; object get is enough)
ROOT_CID=$(python3 -c "import json;print(json.load(open('$WORK/manifest.json'))['root'])")
IPFS_PATH="$ROOT_C" "$CIPFS" object get "$ROOT_CID" >/dev/null 2>&1 || fail "root $ROOT_CID does not resolve"
echo "   root $ROOT_CID resolves"

echo "ALL PUBLIC CAR INGEST TESTS PASS"
