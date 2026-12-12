#!/usr/bin/env bash
# CAR -> Nostr relay -> IPFS repo proof (docs/FRACTAL_PROTOCOL.md §7):
#   1. Export the deployed docs/wasm/ playground DAG as a CAR on BPro (arm64)
#   2. Fractal-packetize the CAR (16 KiB slices, < NOSTR_STORE_MAX_EVENT 60000)
#   3. Publish kind 39078 (manifest) + kind 39079 (base64 slices) to Nostr
#   4. On M1 (arm64): fetch manifest + slices ONLY from the Nostr relay,
#      Schnorr-verify every event, intentionally omit 1 leaf to force XOR
#      repair, reconstruct the CAR (exact SHA-256), dag import into a fresh
#      repo, assert imported root == original root, and cat index.html
set -euo pipefail
export CURL_HOME=${CURL_HOME:-/nonexistent}

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
IPFS_BIN="${IPFS_BIN:-$ROOT/main/ipfs}"
RELEASE_TAG="${RELEASE_TAG:-v0.6.5}"
VER="${RELEASE_TAG#v}"
REPO="${RELEASE_REPO:-RandyMcMillan/c-ipfs}"
M1_SSH="${M1_SSH:-git@DeepSpaceM1.local}"
RELAY="${NOSTR_RELAY:-ws://209.38.92.146:7777}"
WORK="$(mktemp -d /tmp/cipfs-fractal-car.XXXXXX)"
REMOTE_DIR="/tmp/cipfs-fractal-car-$$"

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

ssh_clean() {
    local host="$1"
    local out err rc=0
    out="$(mktemp /tmp/cipfs-ssh-out.XXXXXX)"
    err="$(mktemp /tmp/cipfs-ssh-err.XXXXXX)"
    { printf 'echo __CIPFS_OUT__\n'; cat; } |
        ssh -o ConnectTimeout=8 -o BatchMode=yes "$host" 'bash -s' >"$out" 2>"$err" || rc=$?
    sed -n '/^__CIPFS_OUT__$/,$p' "$out" | tail -n +2
    if [ "$rc" -ne 0 ]; then
        grep -vE 'GNUmakefile|^Makefile$|\.bashrc' "$err" >&2 || true
    fi
    rm -f "$out" "$err"
    [ "$rc" -eq 0 ] || fail "remote command on $host failed (rc=$rc)"
}

ssh_upload() {
    local host="$1" dest="$2"
    base64 | ssh -o ConnectTimeout=30 -o BatchMode=yes "$host" \
        "python3 -c 'import sys,base64;open(sys.argv[1],\"wb\").write(base64.b64decode(sys.stdin.buffer.read()))' '$dest'" >/dev/null 2>&1 ||
        fail "upload to $host:$dest failed"
}

cleanup() {
    ssh -o ConnectTimeout=5 -o BatchMode=yes "$M1_SSH" "rm -rf '$REMOTE_DIR'" >/dev/null 2>&1 || true
    rm -rf "$WORK"
}
trap cleanup EXIT

say "1/4 exporting docs/wasm/ DAG as CAR on $(uname -s) $(uname -m)"
rm -rf "$WORK/sender-repo"
IPFS_PATH="$WORK/sender-repo" "$IPFS_BIN" init >/dev/null 2>&1
CAR_ROOT=$(IPFS_PATH="$WORK/sender-repo" "$IPFS_BIN" add -r docs/wasm 2>&1 | awk '$NF == "wasm" {print $2}')
[ -n "$CAR_ROOT" ] || fail "could not determine docs/wasm root CID"
IPFS_PATH="$WORK/sender-repo" "$IPFS_BIN" dag export "$CAR_ROOT" > "$WORK/site.car"
CAR_SHA=$(shasum -a 256 "$WORK/site.car" | awk '{print $1}')
echo "CAR root=$CAR_ROOT bytes=$(stat -f %z "$WORK/site.car") sha256=$CAR_SHA"

say "2/4 packetizing CAR + publishing kinds 39078/39079 to $RELAY"
START_TS=$(date +%s)
"$IPFS_BIN" fractal packetize "$WORK/site.car" --out-dir "$WORK/pack" --leaf-size 16384 >/dev/null
KEY_HEX=$(openssl rand -hex 32)
publish_event() {
    local log="$WORK/pub.log"
    for attempt in 1 2 3 4; do
        if "$IPFS_BIN" nostr note "$@" --relay "$RELAY" > "$log.out" 2> "$log" &&
           grep -q "published (relay OK)" "$log"; then
            grep '^{' "$log.out" | head -n 1
            return 0
        fi
        echo "publish attempt $attempt failed; retrying" >&2
        sleep $((attempt * 2))
    done
    cat "$log" >&2
    fail "relay did not accept event after 4 attempts"
}
MEV=$(publish_event --seckey "$KEY_HEX" --kind 39078 \
    --tag "t=fractal-manifest" --tag "root=$CAR_ROOT" --tag "sha256=$CAR_SHA" \
    --content "$(cat "$WORK/pack/manifest.json")")
PUB_HEX=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["pubkey"])' "$MEV")
# Syndicate ONLY base slices (leaves + leaf-level parities: left == "" and
# stored_length <= leaf_size). Internal nodes and higher-level parities are
# rebuilt bottom-up by `fractal reconstruct`, and exceed the 60,000-byte
# Nostr content limit once base64-encoded.
BASE_IDS=$(python3 -c "import json; m=json.load(open('$WORK/pack/manifest.json')); print(' '.join(s['id'] for s in m['slices'] if not s['left'] and s['stored_length'] <= m['leaf_size']))")
COUNT=0
for sid in $BASE_IDS; do
    b64=$(base64 < "$WORK/pack/slices/$sid.bin" | tr -d '\n')
    publish_event --seckey "$KEY_HEX" --kind 39079 \
        --tag "slice=$sid" --tag "root=$CAR_ROOT" --content "$b64" >/dev/null
    COUNT=$((COUNT + 1))
    sleep 0.2
done
echo "published 1 manifest + $COUNT base-slice events (signed by $PUB_HEX)"

say "3/4 M1 ($M1_SSH) fetching CAR purely from Nostr relay + XOR-repairing omitted leaf"
ssh_clean "$M1_SSH" <<EOF
rm -rf '$REMOTE_DIR'
mkdir -p '$REMOTE_DIR/repo' '$REMOTE_DIR/slices'
EOF
if [ "$RELEASE_TAG" = "local" ]; then
    ssh -o ConnectTimeout=8 "$M1_SSH" "mkdir -p '$REMOTE_DIR/bin'" >/dev/null 2>&1
    ssh_upload "$M1_SSH" "$REMOTE_DIR/bin/c-ipfs" < "$IPFS_BIN"
    CIPFS_SETUP="CIPFS='$REMOTE_DIR/bin/c-ipfs'; chmod +x \"\$CIPFS\""
else
    curl -fsSL --max-time 120 "https://github.com/$REPO/releases/download/$RELEASE_TAG/c-ipfs_${VER}_darwin_arm64.tar.gz" -o "$WORK/cipfs-arm64.tar.gz"
    ssh_upload "$M1_SSH" "$REMOTE_DIR/cipfs-arm64.tar.gz" < "$WORK/cipfs-arm64.tar.gz"
    CIPFS_SETUP="tar -xzf '$REMOTE_DIR/cipfs-arm64.tar.gz' -C '$REMOTE_DIR'; CIPFS=\$(echo '$REMOTE_DIR'/c-ipfs_*_darwin_arm64/bin/c-ipfs)"
fi
ssh_upload "$M1_SSH" "$REMOTE_DIR/index.html.expected" < docs/wasm/index.html
ssh_clean "$M1_SSH" <<EOF
set -e
$CIPFS_SETUP
IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" init >/dev/null 2>&1
sleep 1
EV=\$(IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" nostr req --kind 39078 --since '$START_TS' --search fractal-manifest --limit 5 --relay '$RELAY' 2>/dev/null |
      grep '"root","$CAR_ROOT"' | head -n 1)
[ -n "\$EV" ] || { echo "manifest event not found on relay" >&2; exit 1; }
IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" nostr verify --event "\$EV" >/dev/null || { echo "bad manifest signature" >&2; exit 1; }
python3 -c 'import json,sys; ev=json.loads(sys.argv[1]); open(sys.argv[2],"w").write(ev["content"])' "\$EV" '$REMOTE_DIR/manifest.json'
OMIT=\$(python3 -c "import json; m=json.load(open('$REMOTE_DIR/manifest.json')); print(next(s['id'] for s in m['slices'] if not s['left'] and s['stored_length'] <= m['leaf_size'] and s['kind']==0))")
FETCHED=0
for sid in \$(python3 -c "import json; m=json.load(open('$REMOTE_DIR/manifest.json')); print(' '.join(s['id'] for s in m['slices'] if not s['left'] and s['stored_length'] <= m['leaf_size']))"); do
    if [ "\$sid" = "\$OMIT" ]; then continue; fi
    SEV=\$(IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" nostr req --kind 39079 --since '$START_TS' --search "\$sid" --limit 5 --relay '$RELAY' 2>/dev/null |
           grep '"slice","'\$sid'"' | head -n 1)
    [ -n "\$SEV" ] || { echo "slice \$sid not found on relay" >&2; exit 1; }
    IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" nostr verify --event "\$SEV" >/dev/null || { echo "bad slice signature \$sid" >&2; exit 1; }
    SLICE_DIR='$REMOTE_DIR/slices' python3 -c 'import base64,json,os,sys; ev=json.loads(sys.argv[1]); open(os.path.join(os.environ["SLICE_DIR"], sys.argv[2] + ".bin"), "wb").write(base64.b64decode(ev["content"]))' "\$SEV" "\$sid"
    FETCHED=\$((FETCHED + 1))
done
echo "M1 verified Schnorr signatures on manifest + \$FETCHED slices (omitted \$OMIT for parity repair)"
IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" fractal reconstruct '$REMOTE_DIR/manifest.json' --slices '$REMOTE_DIR/slices' --out '$REMOTE_DIR/site.car'
GOT_SHA=\$(shasum -a 256 '$REMOTE_DIR/site.car' | awk '{print \$1}')
[ "\$GOT_SHA" = '$CAR_SHA' ] || { echo "CAR sha256 mismatch: \$GOT_SHA" >&2; exit 1; }
IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" dag import '$REMOTE_DIR/site.car'
GOT_ROOT=\$(IPFS_PATH='$REMOTE_DIR/repo' "\$CIPFS" cat '$CAR_ROOT/index.html' | shasum -a 256 | awk '{print \$1}')
WANT_HTML_SHA=\$(shasum -a 256 '$REMOTE_DIR/index.html.expected' | awk '{print \$1}')
[ "\$GOT_ROOT" = "\$WANT_HTML_SHA" ] || { echo "cat index.html sha256 mismatch" >&2; exit 1; }
echo "M1 dag import OK: cat $CAR_ROOT/index.html matches docs/wasm/index.html (sha256=\$GOT_ROOT)"
EOF

say "4/4 CAR -> Nostr -> IPFS repo round-trip verified"
echo "ALL FRACTAL CAR NOSTR INTEROP TESTS PASSED"
