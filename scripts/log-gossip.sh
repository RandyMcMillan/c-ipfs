#!/bin/sh
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# log-gossip.sh — pipe log lines to a gossipsub topic and read them back,
# over the node's HTTP API (works against c-ipfs AND kubo with pubsub
# enabled: topics are sent multibase-u encoded, kubo's URL-arg contract).
#
#   ./scripts/log-gossip.sh publish  <topic> <logfile>   # tail -f file -> topic
#   ./scripts/log-gossip.sh say      <topic> "line"      # one line -> topic
#   ./scripts/log-gossip.sh follow   <topic>             # topic -> stdout
#
# Options (env): API=host:port (default 127.0.0.1:5011)
#
# Observe a remote machine: on the remote, `log-gossip.sh publish ops
# /path/to/app.log`; here, `log-gossip.sh follow ops` — both nodes just
# need a mesh path (swarm connect) between them.
set -e
API=${API:-127.0.0.1:5011}

mb_topic() {
    python3 - "$1" <<'PYEOF'
import base64, sys
print('u' + base64.urlsafe_b64encode(sys.argv[1].encode()).rstrip(b'=').decode())
PYEOF
}

decode_stream() {
    # NOTE: python3 -c, not a heredoc — `python3 -` would consume stdin as
    # the PROGRAM, leaving nothing for the pipe data.
    python3 -c '
import base64, json, sys
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        env = json.loads(line)
    except ValueError:
        continue
    d = env.get("data")
    if not d:
        continue
    d = d.lstrip("u")
    d += "=" * (-len(d) % 4)
    try:
        text = base64.urlsafe_b64decode(d).decode("utf-8", "replace")
        sys.stdout.write(text if text.endswith("\n") else text + "\n")
        sys.stdout.flush()
    except Exception:
        pass
'
}

say_line() {
    printf '%s' "$1" | curl -s -m 10 -o /dev/null -X POST -F file=@- \
        "http://$API/api/v0/pubsub/pub?arg=$(mb_topic "$2")"
}

cmd=${1:-}
case "$cmd" in
publish)
    TOPIC=${2:?usage: log-gossip.sh publish <topic> <logfile>}
    FILE=${3:?usage: log-gossip.sh publish <topic> <logfile>}
    echo "log-gossip: publishing $FILE -> topic '$TOPIC' via $API" >&2
    tail -n 0 -f "$FILE" | while IFS= read -r line; do
        say_line "$line" "$TOPIC" || echo "log-gossip: publish failed (daemon down?)" >&2
    done
    ;;
say)
    TOPIC=${2:?usage: log-gossip.sh say <topic> <line>}
    LINE=${3:?usage: log-gossip.sh say <topic> <line>}
    say_line "$LINE" "$TOPIC"
    ;;
follow)
    TOPIC=${2:?usage: log-gossip.sh follow <topic>}
    echo "log-gossip: following topic '$TOPIC' via $API (ctrl-c to stop)" >&2
    curl -s -N -X POST "http://$API/api/v0/pubsub/sub?arg=$(mb_topic "$TOPIC")" | decode_stream
    ;;
*)
    sed -n '2,15p' "$0" | sed 's/^# \?//'
    exit 1
    ;;
esac
