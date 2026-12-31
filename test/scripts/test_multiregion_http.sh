#!/usr/bin/env bash
# Multi-region (MR) HTTP RPC matrix for a 3-node DigitalOcean burst fleet
# provisioned by scripts/do-fleet.sh (up 3 "syd1,fra1,nyc3" && deploy).
#
# Drives every check through each node's loopback Kubo HTTP RPC API over SSH
# (127.0.0.1:5011 — the writable API is never exposed publicly) and verifies
# the Nostr relay on ws://<ip>:7777 from the local machine.
#
#   MR_IPS="ip0,ip1,ip2" [MR_EXPECT_VERSION=0.6.7] bash test/scripts/test_multiregion_http.sh
#   # or, with /tmp/do-fleet.env present:
#   bash test/scripts/test_multiregion_http.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
IPFS_BIN="${IPFS_BIN:-${REPO_ROOT}/main/ipfs}"
SSH="ssh -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no -o ConnectTimeout=10"
SCP="scp -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no"
API="http://127.0.0.1:5011/api/v0"
MR_EXPECT_VERSION="${MR_EXPECT_VERSION:-}"

if [ -z "${MR_IPS:-}" ]; then
    [ -f /tmp/do-fleet.env ] || { echo "error: set MR_IPS=ip0,ip1,ip2 or run scripts/do-fleet.sh up first" >&2; exit 2; }
    MR_IPS=$(awk '{print $4}' /tmp/do-fleet.env | paste -sd, -)
fi
IFS=',' read -r IP0 IP1 IP2 <<< "$MR_IPS"
[ -n "${IP0:-}" ] && [ -n "${IP1:-}" ] && [ -n "${IP2:-}" ] || { echo "error: need exactly 3 IPs" >&2; exit 2; }

WORK="$(mktemp -d)"
cleanup() {
    [ -n "${SUB_SSH_PID:-}" ] && kill "$SUB_SSH_PID" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

say() { echo "== $*"; }
fail() {
    echo "FAIL: $*" >&2
    for ip in "$IP0" "$IP1" "$IP2"; do
        echo "--- journalctl $ip ---" >&2
        $SSH "root@$ip" "journalctl -u c-ipfs -n 150 --no-pager" >&2 2>/dev/null || true
    done
    exit 1
}

rpost() { # ip path [curl-args...]
    local ip="$1" path="$2"
    shift 2
    local extra=""
    if [ "$#" -gt 0 ]; then
        extra=$(printf '%q ' "$@")
    fi
    $SSH "root@$ip" "curl -fsS --max-time 60 -X POST '$API$path' $extra"
}

say "0/5 version + identity on $IP0, $IP1, $IP2"
IDS=()
for ip in "$IP0" "$IP1" "$IP2"; do
    ver=$($SSH "root@$ip" "/opt/c-ipfs/bin/c-ipfs version | head -1") || fail "ssh/version failed on $ip"
    echo "  $ip: $ver"
    if [ -n "$MR_EXPECT_VERSION" ]; then
        [ "$ver" = "c-ipfs version $MR_EXPECT_VERSION" ] || fail "$ip expected $MR_EXPECT_VERSION, got $ver"
    fi
    id=$($SSH "root@$ip" "curl -fsS --max-time 10 -X POST '$API/id'" | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])') || fail "/id failed on $ip"
    IDS+=("$id")
    echo "    peer: $id"
done

say "1/5 wiring full 3-region mesh"
rpost "$IP0" "/swarm/connect?arg=/ip4/$IP1/tcp/4001/p2p/${IDS[1]}" >/dev/null || fail "connect 0->1 failed"
rpost "$IP1" "/swarm/connect?arg=/ip4/$IP2/tcp/4001/p2p/${IDS[2]}" >/dev/null || fail "connect 1->2 failed"
rpost "$IP2" "/swarm/connect?arg=/ip4/$IP0/tcp/4001/p2p/${IDS[0]}" >/dev/null || fail "connect 2->0 failed"
sleep 3
for ip in "$IP0" "$IP1" "$IP2"; do
    n=$(rpost "$ip" "/swarm/peers" | python3 -c 'import sys,json;print(len(json.load(sys.stdin).get("Peers",[])))') || fail "/swarm/peers failed on $ip"
    echo "  $ip swarm peers: $n"
    [ "$n" -ge 2 ] || fail "$ip sees $n peers, expected >= 2"
done

say "2/5 cross-region Bitswap (node0 adds 256 KiB, node2 cats byte-exact)"
python3 -c 'import sys; sys.stdout.buffer.write(bytes((i * 31 + 7) & 0xff for i in range(256 * 1024)))' > "$WORK/payload.bin"
WANT_SHA=$(shasum -a 256 "$WORK/payload.bin" | awk '{print $1}')
$SCP "$WORK/payload.bin" "root@$IP0:/tmp/mr-payload.bin" >/dev/null || fail "scp to $IP0 failed"
ADD_JSON=$($SSH "root@$IP0" "curl -fsS --max-time 60 -X POST -F 'file=@/tmp/mr-payload.bin' '$API/add?pin=true'; rc=\$?; rm -f /tmp/mr-payload.bin; exit \$rc") || fail "/add failed on $IP0"
CID=$(printf '%s' "$ADD_JSON" | python3 -c 'import sys,json;print(json.load(sys.stdin)["Hash"])')
echo "  CID: $CID"
$SSH "root@$IP2" "curl -fsS --max-time 90 -X POST '$API/cat?arg=$CID'" > "$WORK/got.bin" || fail "/cat failed on $IP2 for $CID"
GOT_SHA=$(shasum -a 256 "$WORK/got.bin" | awk '{print $1}')
[ "$WANT_SHA" = "$GOT_SHA" ] || fail "Bitswap sha256 mismatch: $GOT_SHA != $WANT_SHA"
echo "  PASS: cross-region Bitswap sha256=$GOT_SHA"

say "3/5 cross-region IPNS over DHT (node0 publishes, node2 resolves)"
rpost "$IP0" "/name/publish?arg=$CID" >/dev/null || fail "/name/publish failed on $IP0"
RESOLVED=""
for i in 1 2 3 4 5 6; do
    RESOLVED=$(rpost "$IP2" "/name/resolve?arg=${IDS[0]}" 2>/dev/null | python3 -c 'import sys,json;print(json.load(sys.stdin).get("Path",""))' || true)
    [ "$RESOLVED" = "/ipfs/$CID" ] && break
    sleep 3
done
[ "$RESOLVED" = "/ipfs/$CID" ] || fail "IPNS resolve got '$RESOLVED', expected /ipfs/$CID"
echo "  PASS: cross-region IPNS -> $RESOLVED"

say "4/5 cross-region pubsub (node2 subscribes, node0 publishes)"
$SSH "root@$IP2" "timeout 20 curl -sN -X POST '$API/pubsub/sub?arg=mr-burst'" </dev/null > "$WORK/sub.ndjson" 2>/dev/null &
SUB_SSH_PID=$!
sleep 3
printf 'mr-hello-%s' "$(date +%s)" > "$WORK/msg.txt"
WANT_MSG=$(cat "$WORK/msg.txt")
for i in 1 2 3; do
    rpost "$IP0" "/pubsub/pub?arg=mr-burst" -F "data=@/dev/stdin" < "$WORK/msg.txt" >/dev/null
    sleep 2
    if grep -q "$WANT_MSG" "$WORK/sub.ndjson" 2>/dev/null; then break; fi
    # base64url of the payload also proves delivery
done
kill "$SUB_SSH_PID" 2>/dev/null || true
wait "$SUB_SSH_PID" 2>/dev/null || true
SUB_SSH_PID=""
B64_URL=$(python3 -c 'import base64,sys;print(base64.urlsafe_b64encode(open(sys.argv[1],"rb").read()).decode())' "$WORK/msg.txt")
if grep -q "$WANT_MSG" "$WORK/sub.ndjson" || grep -q "u$B64_URL" "$WORK/sub.ndjson"; then
    echo "  PASS: cross-region pubsub delivered"
else
    cat "$WORK/sub.ndjson" >&2
    fail "node2 did not receive pubsub message from node0"
fi

say "5/5 Nostr relay publish + req read-back on all 3 fleet members"
for ip in "$IP0" "$IP1" "$IP2"; do
    KEY=$(openssl rand -hex 32)
    MARK="mr-relay-$ip-$(date +%s)"
    "$IPFS_BIN" nostr note --seckey "$KEY" --relay "ws://$ip:7777" --content "$MARK" --tag t=c-ipfs-mr >/dev/null
    "$IPFS_BIN" nostr req --relay "ws://$ip:7777" --kind 1 --limit 5 2>/dev/null | grep -q "$MARK" \
        || fail "nostr read-back failed on ws://$ip:7777"
    echo "  PASS: ws://$ip:7777 publish + read-back"
done

echo "ALL 3-REGION MR HTTP MATRIX TESTS PASSED ($IP0, $IP1, $IP2)"
