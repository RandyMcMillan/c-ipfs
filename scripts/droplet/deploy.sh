#!/bin/bash
# c-ipfs droplet self-convergence: track the newest GitHub RELEASE that
# actually ships c-ipfs_<ver>_linux_amd64.tar.gz. A tag whose Release
# workflow failed (e.g. unpushed submodule commits) has zero assets — skip
# it instead of 404ing forever on releases/latest. The service runs
# /opt/c-ipfs/current/bin/c-ipfs.
set -u
REPO=${DEPLOY_REPO:-RandyMcMillan/c-ipfs}
LINK=/opt/c-ipfs/current
LOG=/var/log/c-ipfs-deploy.log

TMP_JSON=$(mktemp)
trap 'rm -f "$TMP_JSON"' EXIT
curl -fsSL --max-time 15 -o "$TMP_JSON" \
  "https://api.github.com/repos/$REPO/releases?per_page=10" || exit 0

read -r TAG VER < <(python3 - "$TMP_JSON" <<'PY'
import json, sys
try:
    with open(sys.argv[1]) as f:
        rels = json.load(f)
except Exception:
    sys.exit(0)
if not isinstance(rels, list):
    sys.exit(0)
for r in rels:
    if r.get("draft") or r.get("prerelease"):
        continue
    tag = r.get("tag_name") or ""
    ver = tag[1:] if tag.startswith("v") else tag
    want = f"c-ipfs_{ver}_linux_amd64.tar.gz"
    if ver and any(a.get("name") == want for a in (r.get("assets") or [])):
        print(tag, ver)
        break
PY
)
[ -n "${TAG:-}" ] || exit 0

DEST="/opt/c-ipfs/$VER"
if [ "$(readlink -f "$LINK")" = "$DEST" ]; then
  exit 0
fi
if [ ! -d "$DEST" ]; then
  TMP=$(mktemp -d)
  if ! curl -fsSL --max-time 300 -o "$TMP/c-ipfs.tar.gz" \
      "https://github.com/$REPO/releases/download/$TAG/c-ipfs_${VER}_linux_amd64.tar.gz"; then
    echo "$(date -u +%FT%TZ) download failed for $TAG (keeping $(readlink -f "$LINK"))" >> "$LOG"
    rm -rf "$TMP"; exit 0
  fi
  tar -xzf "$TMP/c-ipfs.tar.gz" -C /opt/c-ipfs/ || { rm -rf "$TMP"; exit 0; }
  rm -rf "$TMP"
  mv "/opt/c-ipfs/c-ipfs_${VER}_linux_amd64" "$DEST" 2>/dev/null || true
  [ -d "$DEST" ] || { echo "$(date -u +%FT%TZ) EXTRACT FAILED for $TAG" >> "$LOG"; exit 0; }
fi
ln -sfn "$DEST" "$LINK.tmp.$$" && mv -T "$LINK.tmp.$$" "$LINK"
systemctl restart c-ipfs
echo "$(date -u +%FT%TZ) deployed release $VER ($TAG)" >> "$LOG"
