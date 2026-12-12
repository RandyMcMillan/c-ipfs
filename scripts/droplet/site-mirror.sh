#!/bin/bash
# Import the gh-pages repo.car so DNSLink roots are servable from this node.
# Uses the converged release binary (falling back to the source checkout on a
# fresh host before the first release deploy).
set -e
export IPFS_PATH=/root/.c-ipfs
CIPFS_BIN="${CIPFS_BIN:-/opt/c-ipfs/current/bin/c-ipfs}"
if [ ! -x "$CIPFS_BIN" ]; then
    CIPFS_BIN=/root/c-ipfs/main/ipfs
fi
M=$(curl -sf -m 30 https://randymcmillan.github.io/c-ipfs/repo-manifest.json) || exit 0
ROOT=$(echo "$M" | python3 -c 'import sys,json;print(json.load(sys.stdin)["root"])' 2>/dev/null)
[ -n "$ROOT" ] || exit 0
MARK=/root/.site-mirror-root
[ "$(cat $MARK 2>/dev/null)" = "$ROOT" ] && exit 0
curl -sf -m 600 -o /tmp/repo.car https://randymcmillan.github.io/c-ipfs/repo.car || exit 0
{
  echo "$(date -u +%FT%TZ) importing site root $ROOT"
  "$CIPFS_BIN" dag import /tmp/repo.car && echo "$ROOT" > $MARK
  rm -f /tmp/repo.car
} >> /var/log/site-mirror.log 2>&1
