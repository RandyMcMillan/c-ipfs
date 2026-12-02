#!/bin/bash
# Self-host the c-ipfs repository using IPFS
# Usage: ./scripts/selfhost.sh [IPFS_PATH]

set -e

# NOTE: the default is deliberately NOT ~/.ipfs — that path usually belongs
# to a kubo/IPFS Desktop install (leveldb/flatfs), which c-ipfs cannot open.
IPFS_PATH="${1:-${IPFS_PATH:-$HOME/.c-ipfs}}"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"

echo "=== c-ipfs Self-Host ==="
echo "IPFS_PATH: $IPFS_PATH"
echo "Repo root: $REPO_ROOT"

# Init if needed; refuse repos c-ipfs cannot open (kubo leveldb/flatfs)
if [ ! -d "$IPFS_PATH" ]; then
    echo "Initializing IPFS repo..."
    IPFS_PATH="$IPFS_PATH" "$REPO_ROOT/main/ipfs" init
elif python3 -c "import json,sys; c=json.load(open('$IPFS_PATH/config')); sys.exit(0 if c.get('Datastore',{}).get('type')=='mount' else 1)" 2>/dev/null; then
    echo "Error: $IPFS_PATH is a kubo repo (mount datastore) — c-ipfs cannot use it." >&2
    echo "       Pass a c-ipfs repo path as the first argument." >&2
    exit 1
fi

# Build a clean tarball of tracked source files (no build artifacts)
ARCHIVE="/tmp/c-ipfs-source.tar.gz"
echo "Archiving tracked source files to $ARCHIVE..."
cd "$REPO_ROOT"
git ls-files --recurse-submodules | tar -czf "$ARCHIVE" -T -

# Compute SHA-256 and size
SHA256=$(shasum -a 256 "$ARCHIVE" | awk '{print $1}')
SIZE=$(stat -f%z "$ARCHIVE" 2>/dev/null || stat -c%s "$ARCHIVE" 2>/dev/null)

echo "Archive SHA-256: $SHA256"
echo "Archive size:    $SIZE bytes"

# Add the archive to IPFS
echo "Adding archive to IPFS..."
ADD_OUTPUT=$(IPFS_PATH="$IPFS_PATH" "$REPO_ROOT/main/ipfs" add "$ARCHIVE" 2>&1) || {
    echo "Error: failed to add archive to IPFS:" >&2
    echo "$ADD_OUTPUT" >&2
    exit 1
}
# c-ipfs prints the root first; chunk lines follow. Match the 'added <cid>'
# shape explicitly — debug scopes (DEBUG in the environment) may interleave
# other lines on stdout.
CID=$(echo "$ADD_OUTPUT" | awk '$1=="added" && $2 ~ /^Qm/ {print $2; exit}')

if [ -z "$CID" ]; then
    echo "Error: no CID in add output:" >&2
    echo "$ADD_OUTPUT" >&2
    exit 1
fi

echo "Archive CID: $CID"
echo ""

# Create a nostr event announcing the self-hosted CID
echo "Nostr announcement event (kind 1064):"
"$REPO_ROOT/main/ipfs" nostr publish --cid "$CID" --content "c-ipfs source archive self-hosted"

echo ""
echo "PIP manifest event (kind 39078):"
"$REPO_ROOT/main/ipfs" nostr manifest --cid "$CID" --sha256 "$SHA256" --size "$SIZE" --path "c-ipfs" --encoding "tar.gz"

echo ""
if command -v c-ipfs >/dev/null 2>&1; then
    RETRIEVE_BIN="c-ipfs"
else
    RETRIEVE_BIN="$REPO_ROOT/main/ipfs"
fi
echo "To retrieve (with this build):"
echo "  IPFS_PATH=$IPFS_PATH $RETRIEVE_BIN get $CID"
echo "Or from any IPFS node once the content is published/reachable:"
echo "  ipfs get $CID"
echo "Gateway (once pinned to a public node): https://ipfs.io/ipfs/$CID"
echo ""
echo "Note: 'nostr sync' needs a reachable nostr relay to fetch from; the"
echo "events above were printed locally, not published."
