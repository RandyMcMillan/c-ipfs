#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# do-public-node.sh — persistent public c-ipfs node on DigitalOcean (#1 infra).
#
# One long-lived droplet running c-ipfs as a public, always-on node:
#   - swarm on 4001 (serves circuit-relay hop + DCUtR + identify to anyone)
#   - gateway on 8080 (public /ipfs/ fetches)
#   - NIP-01 nostr relay on 7777
#   - deploy cron: pulls master every 15 min, rebuilds (serial — the -j8
#     nostril race), restarts the systemd unit on change
#
# This node is the fixed target for the nightly real-NAT workflow
# (.github/workflows/nat-dcutr.yml), release seeding (selfhost pins), DHT
# presence (#8a), and internet soak testing.
#
# Subcommands (state in /tmp/do-public-node.env):
#   create     create the droplet (needs TOKEN env; s-1vcpu-2gb ~$12/mo)
#   provision  build deps + clone + serial make all + systemd + cron (~40 min)
#   verify     peer id, public gateway round-trip, hop reachability
#   ssh        open a shell on the node
#   destroy    delete the droplet
set -euo pipefail

STATE=/tmp/do-public-node.env
API=https://api.digitalocean.com/v2
SSH="ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new -o ConnectTimeout=10"
REGION=syd1
SIZE=s-1vcpu-2gb
IMAGE=ubuntu-24-04-x64
SSH_KEY_ID=61345287
REPO_URL=https://github.com/RandyMcMillan/c-ipfs.git
NAME=c-ipfs-public-syd1

die() { echo "ERROR: $1" >&2; exit 1; }
need_token() { [ -n "${TOKEN:-}" ] || die "TOKEN env var not set (DigitalOcean API token)"; }

api() {
    local m="$1" p="$2" d="${3:-}"
    if [ -n "$d" ]; then
        curl -sf -X "$m" -H "Content-Type: application/json" -H "Authorization: Bearer $TOKEN" -d "$d" "$API$p"
    else
        curl -sf -X "$m" -H "Authorization: Bearer $TOKEN" "$API$p"
    fi
}

case "${1:-}" in
create)
    need_token
    echo "== creating $NAME ($REGION, $SIZE) =="
    ID=$(api POST /droplets "{\"name\":\"$NAME\",\"region\":\"$REGION\",\"size\":\"$SIZE\",\"image\":\"$IMAGE\",\"ssh_keys\":[$SSH_KEY_ID],\"backups\":false,\"ipv6\":true,\"monitoring\":true,\"tags\":[\"c-ipfs\",\"public-node\"]}" \
        | python3 -c 'import sys,json; print(json.load(sys.stdin)["droplet"]["id"])')
    echo "id: $ID — waiting for active"
    IP=""
    for i in $(seq 1 60); do
        j=$(api GET "/droplets/$ID" 2>/dev/null || true)
        st=$(echo "$j" | python3 -c 'import sys,json; print(json.load(sys.stdin)["droplet"]["status"])' 2>/dev/null || true)
        IP=$(echo "$j" | python3 -c 'import sys,json
d=json.load(sys.stdin)["droplet"]
n=[x["ip_address"] for x in d["networks"]["v4"] if x["type"]=="public"]
print(n[0] if n else "")' 2>/dev/null || true)
        [ "$st" = "active" ] && [ -n "$IP" ] && break
        sleep 5
    done
    [ -n "$IP" ] || die "droplet never became active"
    printf 'NODE_ID=%s\nNODE_IP=%s\n' "$ID" "$IP" > "$STATE"
    echo "node: $IP"
    echo "next: $0 provision"
    ;;

provision)
    [ -f "$STATE" ] || die "no $STATE — run create first"
    . "$STATE"
    echo "== provisioning $NODE_IP (build ~40 min on 1 vCPU) =="
    $SSH root@"$NODE_IP" 'bash -s' <<'EOF'
set -e
export DEBIAN_FRONTEND=noninteractive
APT="apt-get -o DPkg::Lock::Timeout=600"
fallocate -l 3G /swapfile 2>/dev/null && chmod 600 /swapfile && mkswap /swapfile >/dev/null && swapon /swapfile || true
$APT update -qq
$APT install -y -qq build-essential git curl python3 ca-certificates \
    libcurl4-openssl-dev libssl-dev zlib1g-dev autoconf automake libtool pkg-config cmake m4 >/dev/null
[ -d /root/c-ipfs ] || git clone -q https://github.com/RandyMcMillan/c-ipfs.git /root/c-ipfs
cd /root/c-ipfs
git pull -q origin master
# .gitmodules uses git@github.com: URLs; the droplet has no GitHub key —
# rewrite to https for the (public) submodules
git config --global url."https://github.com/".insteadOf "git@github.com:"
git submodule update --init --recursive -q
make prepare >/dev/null 2>&1 || true
make all > /tmp/node_build.log 2>&1 || { echo BUILD_FAILED; tail -8 /tmp/node_build.log; exit 1; }
[ -x main/ipfs ] || { echo BUILD_FAILED_NO_BINARY; exit 1; }

# repo + config
export IPFS_PATH=/root/.c-ipfs
[ -f $IPFS_PATH/config ] || ./main/ipfs init >/dev/null
python3 - <<'PY'
import json
p = "/root/.c-ipfs/config"
c = json.load(open(p))
c["Addresses"]["Swarm"] = ["/ip4/0.0.0.0/tcp/4001"]
c["Addresses"]["API"] = "/ip4/127.0.0.1/tcp/4505"
c["Addresses"]["Gateway"] = "/ip4/0.0.0.0/tcp/8080"
c.setdefault("Discovery", {}).setdefault("MDNS", {})["Enabled"] = False
c.setdefault("Nostr", {}).setdefault("Relay", {})
c["Nostr"]["Relay"]["Enabled"] = True
c["Nostr"]["Relay"]["Port"] = 7777
json.dump(c, open(p, "w"), indent=1)
PY

# systemd unit
cat > /etc/systemd/system/c-ipfs.service <<'UNIT'
[Unit]
Description=c-ipfs public node
After=network-online.target
Wants=network-online.target

[Service]
Environment=IPFS_PATH=/root/.c-ipfs
ExecStart=/root/c-ipfs/main/ipfs daemon
Restart=always
RestartSec=5
LimitNOFILE=65536

[Install]
WantedBy=multi-user.target
UNIT
systemctl daemon-reload
systemctl enable -q c-ipfs
systemctl restart c-ipfs

# deploy cron: pull + rebuild + restart on change (serial make: -j races
# nostril/sha256.o between module builds)
cat > /root/deploy.sh <<'DEPLOY'
#!/bin/bash
cd /root/c-ipfs || exit 0
git fetch -q origin master || exit 0
LOCAL=$(git rev-parse HEAD)
REMOTE=$(git rev-parse origin/master)
[ "$LOCAL" = "$REMOTE" ] && exit 0
{
  echo "$(date -u +%FT%TZ) deploying $LOCAL -> $REMOTE"
  git pull -q origin master
  git submodule update --init --recursive -q
  if make all > /tmp/node_build.log 2>&1; then
    systemctl restart c-ipfs
    echo "$(date -u +%FT%TZ) deployed $(git rev-parse --short HEAD)"
  else
    echo "$(date -u +%FT%TZ) BUILD FAILED — keeping old binary"
    git reset -q --hard "$LOCAL"
  fi
} >> /var/log/c-ipfs-deploy.log 2>&1
DEPLOY
chmod +x /root/deploy.sh
( crontab -l 2>/dev/null | grep -v deploy.sh; echo "*/15 * * * * /root/deploy.sh" ) | crontab -

# site mirror: import the gh-pages repo.car so the DNSLink root
# (_dnslink.gnostr.org -> /ipfs/<root>) is servable from THIS node —
# DNSLink names the CID; this makes us an always-on seeder of it.
cat > /root/site-mirror.sh <<'MIRROR'
#!/bin/bash
set -e
export IPFS_PATH=/root/.c-ipfs
M=$(curl -sf -m 30 https://randymcmillan.github.io/c-ipfs/repo-manifest.json) || exit 0
ROOT=$(echo "$M" | python3 -c 'import sys,json;print(json.load(sys.stdin)["root"])' 2>/dev/null)
[ -n "$ROOT" ] || exit 0
MARK=/root/.site-mirror-root
[ "$(cat $MARK 2>/dev/null)" = "$ROOT" ] && exit 0
curl -sf -m 600 -o /tmp/repo.car https://randymcmillan.github.io/c-ipfs/repo.car || exit 0
{
  echo "$(date -u +%FT%TZ) importing site root $ROOT"
  /root/c-ipfs/main/ipfs dag import /tmp/repo.car && echo "$ROOT" > $MARK
  rm -f /tmp/repo.car
} >> /var/log/site-mirror.log 2>&1
MIRROR
chmod +x /root/site-mirror.sh
( crontab -l 2>/dev/null | grep -v site-mirror.sh; echo "7 * * * * /root/site-mirror.sh" ) | crontab -

sleep 6
systemctl is-active c-ipfs
journalctl -u c-ipfs --no-pager -n 5 | grep -a "is ready" || true
NODE_PEER=$(journalctl -u c-ipfs --no-pager | sed -n 's/.*Daemon for \([^ ]*\) is ready.*/\1/p' | head -1)
echo "NODE_PEER=$NODE_PEER"
echo NODE_PROVISIONED
EOF
    echo "== provision done — next: $0 verify =="
    ;;

verify)
    [ -f "$STATE" ] || die "no $STATE"
    . "$STATE"
    PEER=$($SSH root@"$NODE_IP" "journalctl -u c-ipfs --no-pager | sed -n 's/.*Daemon for \([^ ]*\) is ready.*/\1/p' | head -1" < /dev/null)
    [ -n "$PEER" ] || die "node peer id not found (is c-ipfs.service running?)"
    echo "peer id: $PEER"
    echo "== public gateway round-trip =="
    $SSH root@"$NODE_IP" 'echo "c-ipfs public node $(date -u +%FT%TZ)" > /tmp/nodehello.txt && IPFS_PATH=/root/.c-ipfs ./c-ipfs/main/ipfs add /tmp/nodehello.txt 2>/dev/null | tail -1' < /dev/null > /tmp/node_add.out || true
    CID=$(awk '{print $2}' /tmp/node_add.out | tail -1)
    [ -n "$CID" ] || die "add on node failed"
    echo "added: $CID"
    curl -sf -m 15 "http://$NODE_IP:8080/ipfs/$CID" || die "public gateway fetch failed"
    echo "== summary =="
    echo "swarm:   /ip4/$NODE_IP/tcp/4001/p2p/$PEER"
    echo "gateway: http://$NODE_IP:8080"
    echo "nostr:   ws://$NODE_IP:7777"
    printf 'NODE_ID=%s\nNODE_IP=%s\nNODE_PEER=%s\n' "$NODE_ID" "$NODE_IP" "$PEER" > "$STATE"
    ;;

ssh)
    [ -f "$STATE" ] || die "no $STATE"
    . "$STATE"
    ssh root@"$NODE_IP"
    ;;

destroy)
    need_token
    [ -f "$STATE" ] || die "no $STATE"
    . "$STATE"
    echo "== deleting $NODE_ID =="
    api DELETE "/droplets/$NODE_ID" >/dev/null 2>&1 || echo "delete failed (already gone?)"
    rm -f "$STATE"
    echo "destroyed."
    ;;

*)
    sed -n '2,24p' "$0"
    exit 1
    ;;
esac
