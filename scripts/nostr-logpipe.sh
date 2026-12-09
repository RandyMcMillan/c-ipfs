#!/usr/bin/env bash
# nostr-logpipe — move daemon debug logs between machines over nostr DMs.
#
# The well-known logpipe identity is DERIVED, not secret: its seckey is
# sha256("c-ipfs-logpipe"), so any machine can read the pipe. The point is
# reachability from anywhere a relay is reachable (headless MM debugging),
# not confidentiality — do not pipe secrets.
#
#   scripts/nostr-logpipe.sh send <file> [--relay <ws-url>]...
#       Split <file> into DM-sized chunks and DM each (nip04, kind 4) from
#       the logpipe identity to itself. One second between chunks keeps the
#       relay's created_at ordering unambiguous.
#
#   scripts/nostr-logpipe.sh recv [--relay <ws-url>]... [--limit <n>]
#       Fetch and print the pipe's DMs in arrival order (oldest first),
#       reassembling the chunked file on stdout. Metadata goes to stderr.
#
# Typical use:
#   tail -c 200000 /path/daemon.log | scripts/nostr-logpipe.sh send /dev/stdin
#   scripts/nostr-logpipe.sh recv > remote.log          # from any machine
set -u

RELAYS=()
MODE=${1:-}
shift || true
FILE=""

while [ $# -gt 0 ]; do
    case "$1" in
        --relay) RELAYS+=("$2"); shift 2 ;;
        --limit) LIMIT="$2"; shift 2 ;;
        *) [ "$MODE" = send ] && FILE="$1"; shift ;;
    esac
done
LIMIT=${LIMIT:-50}
[ ${#RELAYS[@]} -eq 0 ] && RELAYS=("ws://209.38.92.146:7777")

IPFS=${IPFS:-c-ipfs}
LOGS_SEC=$(printf 'c-ipfs-logpipe' | shasum -a 256 | awk '{print $1}')
# NOTE: global flags go AFTER the subcommand (ipfs nostr <verb> --seckey ...)
LOGS_PUB=$("$IPFS" nostr note --seckey "$LOGS_SEC" --content logpipe-key-probe 2>/dev/null \
    | python3 -c 'import sys,json; print(json.load(sys.stdin)["pubkey"])')
if [ -z "${LOGS_PUB:-}" ] || [ "${#LOGS_PUB}" -ne 64 ]; then
    echo "error: could not derive the logpipe pubkey (is '$IPFS' on PATH?)" >&2
    exit 1
fi

RELAY_ARGS=()
for r in "${RELAYS[@]}"; do RELAY_ARGS+=(--relay "$r"); done

case "$MODE" in
    send)
        [ -n "$FILE" ] || { echo "usage: $0 send <file> [--relay <url>]..." >&2; exit 2; }
        [ -r "$FILE" ] || { echo "error: cannot read $FILE" >&2; exit 1; }
        CHUNK_DIR=$(mktemp -d /tmp/logpipe.XXXXXX)
        trap 'rm -rf "$CHUNK_DIR"' EXIT
        # 60000-byte chunks: dm --file cap is 60000 bytes
        split -b 60000 "$FILE" "$CHUNK_DIR/chunk" || exit 1
        n=0
        for c in "$CHUNK_DIR"/chunk*; do
            "$IPFS" nostr dm send --seckey "$LOGS_SEC" --to "$LOGS_PUB" \
                --file "$c" "${RELAY_ARGS[@]}" >/dev/null 2>&1 \
                && echo "chunk $n sent" >&2 || { echo "chunk $n FAILED" >&2; exit 1; }
            n=$((n + 1))
            sleep 1
        done
        echo "logpipe: $n chunk(s) of $(wc -c < "$FILE" | tr -d ' ') bytes sent" >&2
        ;;
    recv)
        # dm recv --raw prints verbatim bodies (newlines preserved), so a
        # chunked log reassembles byte-for-byte.
        "$IPFS" nostr dm recv --seckey "$LOGS_SEC" --with "$LOGS_PUB" \
            --limit "$LIMIT" --raw "${RELAY_ARGS[@]}" 2>/dev/null
        ;;
    *)
        sed -n '2,20p' "$0" >&2
        exit 2
        ;;
esac
