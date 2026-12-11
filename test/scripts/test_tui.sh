#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# TUI smoke test (#36): the dashboard renders live panels in a pty and
# exits on 'q'. Also guards the API-latency fix (the dashboard is useless
# if requests stall — asserts the session captured fresh data).
set -euo pipefail

CIPFS="${1:-./main/ipfs}"
[ -x "$CIPFS" ] || { echo "SKIP: c-ipfs binary $CIPFS not found"; exit 0; }
if ! "$CIPFS" help 2>&1 | grep -q '^  tui '; then
    echo "SKIP: C tui verb is disabled (FROZEN in main/main.c); ratatui cipfs-tui is covered by rust.yml (tui_render.rs)"
    exit 0
fi
command -v script >/dev/null || { echo "SKIP: script(1) not available"; exit 0; }

R=$(mktemp -d /tmp/tuitest.XXXXXX)
LOG=$(mktemp /tmp/tuiout.XXXXXX)
PIDS=""
fail() { echo "FAIL: $1" >&2; exit 1; }
cleanup() { for p in $PIDS; do kill -9 "$p" 2>/dev/null || true; done; rm -rf "$R" "$LOG"; }
trap cleanup EXIT

IPFS_PATH="$R" "$CIPFS" init >/dev/null 2>&1 || fail "init"
python3 - "$R/config" <<'PYEOF'
import json, sys
p = sys.argv[1]
c = json.load(open(p))
c['Bootstrap'] = []
c['Addresses']['API'] = '/ip4/127.0.0.1/tcp/5899'
c['Addresses']['Swarm'] = ['/ip4/0.0.0.0/tcp/4899']
c.setdefault('Discovery', {}).setdefault('MDNS', {})['Enabled'] = False
json.dump(c, open(p, 'w'), indent=2)
PYEOF
IPFS_PATH="$R" "$CIPFS" daemon > "$R/daemon.log" 2>&1 & PIDS="$PIDS $!"
# wait for the API to actually answer (a fixed sleep raced slow runners:
# the TUI started before the daemon and the pty capture came back empty)
for i in $(seq 1 30); do
    curl -s -m 1 -X POST http://127.0.0.1:5899/api/v0/version >/dev/null 2>&1 && break
    sleep 1
done

# pty probe with one retry: under load `script` can drop the session before
# the TUI's first frame lands (observed as a Broken pipe on the 'q' writer
# and an empty capture in CI)
for attempt in 1 2; do
    (sleep 6; printf 'q') | IPFS_PATH="$R" script -q "$LOG" "$CIPFS" tui >/dev/null 2>&1 || true
    grep -aq "c-ipfs watch" "$LOG" && break
    echo "  tui attempt $attempt rendered nothing, retrying..."
done

grep -aq "c-ipfs watch" "$LOG" || fail "header not rendered"
grep -aq "bandwidth" "$LOG" || fail "bandwidth panel missing"
grep -aq "peers (" "$LOG" || fail "peers panel missing"
grep -aq "repo " "$LOG" || fail "repo panel missing"
grep -aq "pubsub" "$LOG" || fail "pubsub panel missing"
grep -aq "daemon unreachable" "$LOG" && fail "daemon was unreachable (API latency regression?)"
ID=$(grep -m1 "Daemon for" "$R/daemon.log" | sed 's/.*Daemon for \([^ ]*\) is ready.*/\1/')
grep -aq "$ID" "$LOG" || fail "live peer id not shown"
echo "PASS: TUI renders live panels (identity, bw, peers, repo, pubsub) and quits on q"
echo "ALL TUI TESTS PASS"
