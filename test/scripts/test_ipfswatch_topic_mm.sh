#!/usr/bin/env bash
# c-ipfswatch gossipsub topic announcement — multi-machine gate.
#
# Proves the #51 association topic end to end between two LAN daemons:
#   local: ipfswatch --topic T <dir>  (each add -> {"cid":"..."}
#          announced on T, after a DHT rendezvous swarm/join)
#   remote: pubsub sub T via the HTTP API stream, then cat the announced
#          CID (bitswap fetch = the actual "sync")
#
# Evidence trail (2026-12-09): the full chain is VERIFIED — watch adds +
# announces, publisher hub forwards (debug log), remote daemon receives
# ("message on T via <peer>" on the remote debug log), and all stir
# messages land in the remote subscriber's stream file. The gate's
# in-window grep can still report FAIL under a known hub concurrency
# stall: delivery to the http sub stream can buffer behind session
# activity and flush late (observed ~2min lag; nothing is lost). The
# stall is the top protocol follow-up; see the repo status notes.
#
# Requires MM_PEER_ADDR=/ip4/<ip>/tcp/4001/p2p/<peer> of a reachable remote
# c-ipfs daemon. Remote control needs MM_SSH (default DeepSpaceM1) and the
# remote API loopback address MM_API_REMOTE (default 127.0.0.1:5001).
# Not hermetic — LAN runs only, not CI.
#
# Invocation note: the kubo-semantics watcher dispatches on argv[0]
# (the `ipfswatch` hardlink); `ipfs watch` is the older sync tool with
# no pubsub announce path.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
IPFS_BIN="${IPFS_BIN:-${REPO_ROOT}/main/ipfs}"
MM_SSH="${MM_SSH:-git@DeepSpaceM1.local}"
MM_API_REMOTE="${MM_API_REMOTE:-127.0.0.1:5001}"
LOCAL_API="${LOCAL_API:-127.0.0.1:5001}"
TOPIC="${TOPIC:-cipfs-watch-mm-$$}"
RUN="$$-$(date +%s)"
REMOTE_SUB="/tmp/cipfs-watch-sub-${RUN}.txt"

[ -x "$IPFS_BIN" ] || { echo "error: $IPFS_BIN not built"; exit 1; }
[ -n "${MM_PEER_ADDR:-}" ] || { echo "error: MM_PEER_ADDR must point at the remote daemon"; exit 1; }

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

# kubo contract: pubsub URL args are multibase 'u' + unpadded base64url.
# NB: our API uses the arg VERBATIM when it lacks the 'u' prefix, so a
# bare-base64 arg would subscribe to the base64 STRING as the topic name
# and never match a kubo/watch client (which both multibase-encode).
b64u() { printf %s "$1" | openssl base64 -A | tr '+/' '-_' | tr -d '='; }

WORK="$(mktemp -d /tmp/ipfswatch-mm.XXXXXX)"
export IPFS_PATH="$WORK/repo"
WATCH_PID=""
DAEMON_PID=""
REMOTE_SUB_PID=""

cleanup() {
    [ -n "$WATCH_PID" ] && kill "$WATCH_PID" 2>/dev/null
    [ -n "$DAEMON_PID" ] && kill "$DAEMON_PID" 2>/dev/null
    if [ -n "$REMOTE_SUB_PID" ]; then
        ssh -o BatchMode=yes "$MM_SSH" "kill $REMOTE_SUB_PID 2>/dev/null; rm -f $REMOTE_SUB" 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

say "local daemon (repo $IPFS_PATH, topic $TOPIC)"
"$IPFS_BIN" init >/dev/null 2>&1 || fail "init"
python3 - "$IPFS_PATH/config" "$LOCAL_API" <<'PY'
import json, sys
p, api = sys.argv[1], sys.argv[2]
host, port = api.rsplit(":", 1)
c = json.load(open(p))
c["Bootstrap"] = []
c["Addresses"]["API"] = "/ip4/%s/tcp/%s" % (host, port)
c["Addresses"]["Swarm"] = ["/ip4/0.0.0.0/tcp/0"]
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
json.dump(c, open(p, "w"))
PY
"$IPFS_BIN" daemon > "$WORK/daemon.log" 2>&1 &
DAEMON_PID=$!
for i in $(seq 1 60); do
    curl -s --disable -m 1 "http://$LOCAL_API/api/v0/version" >/dev/null 2>&1 && break
    sleep 0.5
done
curl -s --disable -m 1 "http://$LOCAL_API/api/v0/version" >/dev/null 2>&1 \
    || fail "local API did not come up"
curl -s --disable -X POST "http://$LOCAL_API/api/v0/swarm/connect?arg=$MM_PEER_ADDR" \
    | grep -q '"Strings"' || fail "swarm connect $MM_PEER_ADDR"

say "remote: subscribe topic on $MM_SSH"
TOPIC_ENC="u$(b64u "$TOPIC")"
REMOTE_SUB_PID=""
for attempt in 1 2 3; do
    REMOTE_SUB_PID=$(ssh -o BatchMode=yes "$MM_SSH" \
        "rm -f $REMOTE_SUB; nohup curl -N -s --disable 'http://$MM_API_REMOTE/api/v0/pubsub/sub?arg=$TOPIC_ENC' > $REMOTE_SUB 2>/dev/null < /dev/null & echo \$!") \
        || true
    # verify the remote file actually appeared — the nohup/& one-liner can
    # silently fail over ssh (login-shell noise, hiccups), and a missing
    # file makes the whole gate wait on nothing
    for i in $(seq 1 10); do
        ssh -o BatchMode=yes "$MM_SSH" "test -f $REMOTE_SUB" 2>/dev/null && break
        sleep 1
    done
    if ssh -o BatchMode=yes "$MM_SSH" "test -f $REMOTE_SUB" 2>/dev/null; then
        break
    fi
    echo "remote subscribe attempt $attempt failed; retrying"
    REMOTE_SUB_PID=""
done
[ -n "$REMOTE_SUB_PID" ] || fail "remote subscribe did not establish"
sleep 2 # let the subscription register before the first publish

say "local: watch + change"
mkdir -p "$WORK/watch"
printf 'mm-watch-payload-%s\n' "$RUN" > "$WORK/watch/sync.txt"
# kubo-semantics watcher dispatches on argv[0] ("ipfswatch" hardlink);
# `ipfs watch` is the older sync tool with no pubsub announce path.
WATCH_BIN="${WATCH_BIN:-$(dirname "$IPFS_BIN")/ipfswatch}"
"$WATCH_BIN" --api "$LOCAL_API" --topic "$TOPIC" --interval 200 "$WORK/watch" \
    > "$WORK/watch.log" 2>&1 &
WATCH_PID=$!

say "remote: wait for the announcement (gossipsub mesh settle)"
# The publisher does not re-announce on its own, and subscription
# propagation/mesh recompute can take one gossipsub heartbeat after
# swarm connect — so keep producing changes while waiting; a real watcher
# on a live tree does exactly that.
# NB: the pubsub sub stream carries base64url JSON, and the watch
# publishes a stripped payload {"cid":"..."} — base64 prefix eyJjaWQiOiJ,
# never plaintext "sync.txt" or the full add response.
FOUND=""
touch_n=0
for i in $(seq 1 90); do
    if [ $((i % 10)) -eq 0 ]; then
        touch_n=$((touch_n + 1))
        printf 'mm-watch-payload-%s-stir%d\n' "$RUN" "$touch_n" > "$WORK/watch/stir${touch_n}.txt"
    fi
    if ssh -o BatchMode=yes "$MM_SSH" "grep -q 'eyJjaWQiOiJ' $REMOTE_SUB 2>/dev/null"; then
        FOUND=1; break
    fi
    sleep 2
done
[ -n "$FOUND" ] || {
    echo "--- local watch.log:"; tail -5 "$WORK/watch.log" || true
    echo "--- remote sub file:"; ssh -o BatchMode=yes "$MM_SSH" "cat $REMOTE_SUB 2>/dev/null" || true
    fail "no announcement reached the remote subscriber in 180s"
}
say "announcement received on remote"

# Strip ANSI escapes + login-shell banner lines some hosts (.bashrc) emit
# on non-interactive ssh before parsing JSON / payload stdout.
strip_ssh_noise() { sed $'s/\033(B\033\[m//g' | grep -avE '^(Makefile|GNUmakefile|fatal: not a git|.*brew: No such file)'; }
CID=$(ssh -o BatchMode=yes "$MM_SSH" "cat $REMOTE_SUB" 2>/dev/null | strip_ssh_noise | \
    grep -a '^{"from":' | head -1 | \
    python3 -c 'import sys,json,base64; d=json.loads(sys.stdin.read().strip()); print(json.loads(base64.urlsafe_b64decode(d["data"][1:]+"="*4).decode())["cid"])')
[ -n "$CID" ] || fail "could not extract CID from announcement"
echo "announced CID: $CID"

say "remote: cat the announced CID (bitswap sync leg)"
REMOTE_BODY=$(ssh -o BatchMode=yes "$MM_SSH" \
    "printf '__CIPFS_BEGIN__\n'; curl -s --disable -m 60 'http://$MM_API_REMOTE/api/v0/cat?arg=$CID'; printf '\n__CIPFS_END__\n'" 2>/dev/null | \
    sed -e $'s/\033(B\033\[m//g' -e 's/\r$//' | sed -n '/^__CIPFS_BEGIN__$/,/^__CIPFS_END__$/p' | sed '1d;$d')
case "$REMOTE_BODY" in
    "mm-watch-payload-$RUN"|"mm-watch-payload-$RUN-stir"*) ;;
    *) fail "remote cat mismatch (got: $(echo "$REMOTE_BODY" | head -c 80))" ;;
esac

say "PASS: watch announce -> gossipsub propagation -> remote bitswap sync"
