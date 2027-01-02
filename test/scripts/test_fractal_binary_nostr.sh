#!/usr/bin/env bash
# Binary -> Fractal -> REAL Nostr relay -> reconstruct -> verify -> EXECUTE
# (docs/FRACTAL_PROTOCOL.md): the full PIP/Fractal transfer loop on an actual
# executable, complementing test_fractal_car_nostr.sh (CAR payload, M1
# receiver) and test_fractal_binary_mm.sh (binary payload, IPFS transport).
#
#   1. sha256 a real built binary (main/c-gnostr)
#   2. fractal packetize (16 KiB slices)
#   3. publish kind 39078 manifest + kind 39079 base64 slices to a REAL
#      nostr relay (default syd1; override NOSTR_RELAY, e.g. wss://offchain.pub)
#   4. in a FRESH local repo: fetch manifest + slices from the relay only,
#      Schnorr-verify every event, intentionally omit 1 leaf to force XOR
#      repair, reconstruct the binary, assert exact SHA-256
#   5. chmod +x the reconstructed binary and EXECUTE it (version probe)
#
# Not CI-hermetic: needs network and a reachable relay, like mm-comms.
set -euo pipefail
export CURL_HOME=${CURL_HOME:-/nonexistent}

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
IPFS_BIN="${IPFS_BIN:-$ROOT/main/ipfs}"
SRC_BIN="${FRACTAL_NOSTR_BINARY:-$ROOT/cmd/c-gnostr/c-gnostr}"
WORK="$(mktemp -d /tmp/cipfs-fractal-bn.XXXXXX)"

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

[ -x "$IPFS_BIN" ] || fail "build first: make all (need $IPFS_BIN)"
[ -x "$SRC_BIN" ] || fail "need the c-gnostr binary ($SRC_BIN)"

# Local relay by default: public relays spam-classify fresh one-off keys
# publishing ~100 large high-kind events — accepted OK:true but never served
# (verified against offchain.pub 2026-12-31). Our own NIP-01 relay is the
# deterministic target; NOSTR_RELAY=wss://host still runs against a public
# relay for those that serve this pattern.
RELAY_PID=""
if [ "${NOSTR_RELAY:-}" = "" ]; then
    RELAY="ws://127.0.0.1:5577"
    if nc -z 127.0.0.1 5577 2>/dev/null; then
        fail "port 5577 already has a listener — a stale relay daemon? kill it first (lsof -nP -iTCP:5577 -sTCP:LISTEN)"
    fi
    IPFS_PATH="$WORK/relay-repo" "$IPFS_BIN" init >/dev/null 2>&1
    python3 - "$WORK/relay-repo" <<'PY'
import json, sys
p = f"{sys.argv[1]}/config"
c = json.load(open(p))
c["Bootstrap"] = []
r = c.setdefault("Nostr", {}).setdefault("Relay", {})
r["Enabled"] = True
r["Port"] = 5577
json.dump(c, open(p, "w"))
PY
    IPFS_PATH="$WORK/relay-repo" "$IPFS_BIN" daemon > "$WORK/relay.log" 2>&1 &
    RELAY_PID=$!
    for i in $(seq 1 30); do nc -z 127.0.0.1 5577 2>/dev/null && break; sleep 1; done
    nc -z 127.0.0.1 5577 2>/dev/null || { tail -5 "$WORK/relay.log" >&2; fail "local relay did not start"; }
else
    RELAY="$NOSTR_RELAY"
    command -v nc >/dev/null && nc -z -w 3 "${RELAY#ws://}" "${RELAY##*:}" 2>/dev/null \
        || say "WARNING: $RELAY did not answer a TCP probe; proceeding anyway"
fi

cleanup() {
    kill "${RELAY_PID:-0}" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

BIN_NAME="$(basename "$SRC_BIN")"
BIN_SHA=$(shasum -a 256 "$SRC_BIN" | awk '{print $1}')
BIN_BYTES=$(stat -f %z "$SRC_BIN")
echo "binary: $SRC_BIN bytes=$BIN_BYTES sha256=$BIN_SHA"

say "1/5 packetizing into fractal slices"
# leaf size keeps both limits satisfied: base64(slice) < 60000-byte nostr
# content cap, and the manifest for this payload stays under it too.
"$IPFS_BIN" fractal packetize "$SRC_BIN" --out-dir "$WORK/pack" --leaf-size 32768 >/dev/null

say "2/5 publishing manifest + slices to $RELAY"
START_TS=$(date +%s)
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
    --tag "t=fractal-binary" --tag "root=$BIN_SHA" --tag "sha256=$BIN_SHA" \
    --tag "name=$BIN_NAME" --tag "bytes=$BIN_BYTES" \
    --content "$(cat "$WORK/pack/manifest.json")")
PUB_HEX=$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["pubkey"])' "$MEV")
BASE_IDS=$(python3 -c "import json; m=json.load(open('$WORK/pack/manifest.json')); print(' '.join(s['id'] for s in m['slices'] if not s['left'] and s['stored_length'] <= m['leaf_size']))")
COUNT=0
for sid in $BASE_IDS; do
    b64=$(base64 < "$WORK/pack/slices/$sid.bin" | tr -d '\n')
    publish_event --seckey "$KEY_HEX" --kind 39079 \
        --tag "slice=$sid" --tag "root=$BIN_SHA" --content "$b64" >/dev/null
    COUNT=$((COUNT + 1))
    # pace the churn: the relay server has a pre-existing use-after-close
    # race on rapid connect/publish/disconnect cycles (NULL fn-pointer call,
    # relay service thread, reproduced 2026-12-31 with a 30-parallel burst).
    # Sustained connections (xver gate) are unaffected; pacing sidesteps it
    # until the relay teardown is fixed.
    sleep 0.7
done
echo "published 1 manifest + $COUNT base-slice events (signed by $PUB_HEX)"

say "3/5 fresh repo fetching binary purely from the relay + verifying signatures"
RECV_REPO="$WORK/recv-repo"
IPFS_PATH="$RECV_REPO" "$IPFS_BIN" init >/dev/null 2>&1
sleep 1
# Fetch by KIND + since (proven served instantly); the run-unique root tag
# and per-slice tags select our events from the firehose. Author-filtered
# queries work but lag fresh authors by minutes on offchain.pub; NIP-50
# search only indexes content, and our identifiers live in tags.
ALLEV=$(IPFS_PATH="$RECV_REPO" "$IPFS_BIN" nostr req \
        --kind 39078 --kind 39079 --since "$START_TS" --limit 250 \
        --relay "$RELAY" 2>/dev/null || true)
EV=$(printf '%s' "${ALLEV}" | grep "\"root\",\"$BIN_SHA\"" | head -n 1 || true)
[ -n "$EV" ] || fail "manifest event not found on $RELAY"
IPFS_PATH="$RECV_REPO" "$IPFS_BIN" nostr verify --event "$EV" >/dev/null \
    || fail "bad manifest signature"
python3 -c 'import json,sys; ev=json.loads(sys.argv[1]); open(sys.argv[2],"w").write(ev["content"])' "$EV" "$WORK/manifest.json" \
    || fail "manifest extraction failed"
mkdir -p "$WORK/slices"
OMIT=$(python3 -c "import json; m=json.load(open('$WORK/manifest.json')); print(next(s['id'] for s in m['slices'] if not s['left'] and s['stored_length'] <= m['leaf_size'] and s['kind']==0))" || true)
[ -n "$OMIT" ] || fail "could not pick an omitted leaf for the repair check"
FETCHED=0
for sid in $BASE_IDS; do
    if [ "$sid" = "$OMIT" ]; then continue; fi
    SEV=$(printf '%s' "${ALLEV}" | grep "\"slice\",\"$sid\"" | head -n 1 || true)
    [ -n "$SEV" ] || fail "slice $sid not found on $RELAY"
    IPFS_PATH="$RECV_REPO" "$IPFS_BIN" nostr verify --event "$SEV" >/dev/null \
        || fail "bad slice signature $sid"
    SLICE_DIR="$WORK/slices" python3 -c 'import base64,json,os,sys; ev=json.loads(sys.argv[1]); open(os.path.join(os.environ["SLICE_DIR"], sys.argv[2] + ".bin"), "wb").write(base64.b64decode(ev["content"]))' "$SEV" "$sid"
    FETCHED=$((FETCHED + 1))
done
echo "verified Schnorr signatures on manifest + $FETCHED slices (omitted $OMIT for parity repair)"

say "4/5 reconstructing + bit-level verification"
"$IPFS_BIN" fractal reconstruct "$WORK/manifest.json" --slices "$WORK/slices" \
    --out "$WORK/reconstructed" >/dev/null
GOT_SHA=$(shasum -a 256 "$WORK/reconstructed" | awk '{print $1}')
[ "$GOT_SHA" = "$BIN_SHA" ] || fail "reconstructed sha256 mismatch: $GOT_SHA != $BIN_SHA"
echo "reconstructed $BIN_NAME: sha256=$GOT_SHA (bit-exact, 1 leaf XOR-repaired)"

say "5/5 EXECUTING the reconstructed binary"
chmod +x "$WORK/reconstructed"
R_BIN="$WORK/reconstructed"
EXEC_OK=0
for probe in "version" "--version" "-v"; do
    if OUT=$("$R_BIN" $probe 2>&1) && [ -n "$OUT" ]; then
        echo "exec: $BIN_NAME $probe -> $(echo "$OUT" | head -n 1)"
        EXEC_OK=1
        break
    fi
done
[ "$EXEC_OK" = 1 ] || fail "reconstructed binary did not execute (all version probes empty/failing)"

say "ALL FRACTAL BINARY NOSTR INTEROP TESTS PASSED (broadcast -> reconstruct -> verify -> execute)"
