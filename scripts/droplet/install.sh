#!/usr/bin/env bash
# Install the tracked public-node ops files (scripts/droplet/) onto a droplet.
# Run as root on the droplet:
#   bash /tmp/c-ipfs-droplet/install.sh
# Idempotent: re-running updates scripts/units and replaces (never duplicates)
# the managed cron entries. Preserves unrelated crontab lines.
set -euo pipefail

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[ "$(id -u)" -eq 0 ] || { echo "error: run as root" >&2; exit 1; }

install -m 755 "$SRC/deploy.sh" /root/deploy.sh
install -m 755 "$SRC/site-mirror.sh" /root/site-mirror.sh
install -m 644 "$SRC/relays.yml" /root/relays.yml
install -m 644 "$SRC/c-ipfs.service" /etc/systemd/system/c-ipfs.service
mkdir -p /etc/systemd/system/c-ipfs.service.d
install -m 644 "$SRC/c-ipfs-release-override.conf" /etc/systemd/system/c-ipfs.service.d/override.conf

if [ ! -f /root/.c-ipfs/config ]; then
    mkdir -p /root/.c-ipfs
    if [ -x /opt/c-ipfs/current/bin/c-ipfs ]; then
        IPFS_PATH=/root/.c-ipfs /opt/c-ipfs/current/bin/c-ipfs init >/dev/null
    elif [ -x /root/c-ipfs/main/ipfs ]; then
        IPFS_PATH=/root/.c-ipfs /root/c-ipfs/main/ipfs init >/dev/null
    fi
fi

if [ ! -x /opt/c-ipfs/current/bin/c-ipfs ]; then
    /root/deploy.sh || true
fi

systemctl daemon-reload
systemctl enable -q c-ipfs
if [ -x /opt/c-ipfs/current/bin/c-ipfs ] || [ -x /root/c-ipfs/main/ipfs ]; then
    systemctl restart c-ipfs
fi

TMP_CRON=$(mktemp)
trap 'rm -f "$TMP_CRON"' EXIT
crontab -l 2>/dev/null | grep -vE '/root/(deploy|site-mirror)\.sh|nostr crawl' > "$TMP_CRON" || true
cat "$SRC/crontab" >> "$TMP_CRON"
crontab "$TMP_CRON"

echo "installed droplet ops from $SRC"
