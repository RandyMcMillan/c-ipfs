#!/usr/bin/env bash
# do-standing.sh — the STANDING MM/R rendezvous fleet.
#
# A small, always-on set of c-ipfs nodes (separate from the transient churn
# fleet managed by do-fleet.sh — different name prefix AND tag, so
# `do-fleet.sh down` never touches these). Purpose: CI-visible rendezvous
# targets without any repo secret — GitHub runners reach these over the
# public internet (swarm 4001 + nostr relay 7777), and the pinned addrs ride
# in test/mmr-fleet.env. See docs/PLAN_MMMR_EXPANSION.md and the
# mmr-rendezvous workflow.
#
#   do-standing.sh up 3 "ams3,nyc1,sgp1"   # create + reserved IP + provision
#   do-standing.sh pin                    # pin the rendezvous test object on all
#   do-standing.sh env                    # emit test/mmr-fleet.env
#   do-standing.sh status                 # version/health per node
#   do-standing.sh down                   # destroy droplets + reserved IPs
#
# Needs: TOKEN (DigitalOcean API). Run from the repo root.

set -u
cd "$(dirname "$0")/.."

TOKEN="${TOKEN:-$(security find-generic-password -s digital-ocean-shared-api-key -w 2>/dev/null)}"
[ -n "$TOKEN" ] || { echo "error: TOKEN (DigitalOcean API) not available" >&2; exit 2; }
export TOKEN

API="https://api.digitalocean.com/v2"
SIZE="${SIZE:-s-1vcpu-1gb}"
IMAGE="${IMAGE:-ubuntu-24-04-x64}"
SSH_KEY_ID="${SSH_KEY_ID:-$(curl -fsS -H "Authorization: Bearer $TOKEN" "$API/account/keys" | python3 -c 'import sys,json; print(json.load(sys.stdin)["ssh_keys"][0]["id"])')}"
SSH="ssh -n -o BatchMode=yes -o ConnectTimeout=15 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null"
PREFIX="c-ipfs-standing"
TAG="standing"

die() { echo "error: $*" >&2; exit 1; }
api() { # method path [json]
    local m=$1 p=$2 d=${3:-}
    if [ -n "$d" ]; then
        curl -fsS -X "$m" -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" -d "$d" "$API$p"
    else
        curl -fsS -X "$m" -H "Authorization: Bearer $TOKEN" "$API$p"
    fi
}

droplet_ip() { # id -> active ip
    local id=$1 i st ip
    for i in $(seq 1 60); do
        read -r st ip <<<"$(api GET "/droplets/$id" | python3 -c 'import sys,json
d=json.load(sys.stdin)["droplet"]
v4=d["networks"]["v4"]
print(d["status"], v4[0]["ip_address"] if v4 else "")')"
        if [ "$st" = "active" ] && [ -n "$ip" ]; then echo "$ip"; return 0; fi
        sleep 5
    done
    return 1
}

wait_ssh() {
    local ip=$1 i
    for i in $(seq 1 36); do
        $SSH root@$ip true </dev/null >/dev/null 2>&1 && return 0
        sleep 5
    done
    die "ssh to $ip not ready after 180s"
}

provision() { # ip — same recipe as do-fleet.sh (latest release + relay + systemd)
    local ip=$1 ver
    wait_ssh "$ip"
    ver=$(curl -fsSL --max-time 15 "https://api.github.com/repos/RandyMcMillan/c-ipfs/releases/latest" \
          | awk -F'"' '/"tag_name"/ {print $4; exit}' | sed 's/^v//')
    $SSH "root@$ip" bash -s "$ver" <<'REMOTE'
set -e
ver="$1"
cd /root
curl -fsSL --max-time 300 -o c-ipfs.tar.gz \
    "https://github.com/RandyMcMillan/c-ipfs/releases/download/v${ver}/c-ipfs_${ver}_linux_amd64.tar.gz"
tar -xzf c-ipfs.tar.gz
mv "c-ipfs_${ver}_linux_amd64" /opt/c-ipfs
mkdir -p /root/.c-ipfs
IPFS_PATH=/root/.c-ipfs /opt/c-ipfs/bin/c-ipfs init >/dev/null 2>&1 || true
python3 - <<'PY'
import json
p = "/root/.c-ipfs/config"
c = json.load(open(p))
c["Bootstrap"] = []
c["Nostr"] = {"Relay": {"Enabled": True, "Port": 7777}}
json.dump(c, open(p, "w"))
PY
cat > /etc/systemd/system/c-ipfs.service <<'UNIT'
[Unit]
Description=c-ipfs standing rendezvous node
After=network.target

[Service]
Environment=IPFS_PATH=/root/.c-ipfs
ExecStart=/opt/c-ipfs/bin/c-ipfs daemon
Restart=on-failure

[Install]
WantedBy=multi-user.target
UNIT
systemctl daemon-reload
systemctl enable --now c-ipfs
sleep 3
/opt/c-ipfs/bin/c-ipfs version | head -1
REMOTE
}

cmd_up() { # count regions
    local n=${1:-3} regions=${2:-"ams3,nyc1,sgp1"}
    local nregions=$(awk -F, '{print NF}' <<< "$regions")
    for i in $(seq 1 "$n"); do
        local r=$(echo "$regions" | cut -d, -f $(( (i - 1) % nregions + 1 )))
        local name="$PREFIX-$(date +%s)-$i"
        echo "creating $name in $r ..."
        local id=$(api POST /droplets "{\"name\":\"$name\",\"region\":\"$r\",\"size\":\"$SIZE\",\"image\":\"$IMAGE\",\"ssh_keys\":[$SSH_KEY_ID],\"backups\":false,\"ipv6\":true,\"monitoring\":false,\"tags\":[\"c-ipfs\",\"$TAG\"]}" \
                   | python3 -c 'import sys,json; print(json.load(sys.stdin)["droplet"]["id"])')
        local ip=$(droplet_ip "$id") || die "no ip for $name"
        echo "  $name ($r) -> $ip (id $id)"
        provision "$ip"
        # reserved IP: stable pinned addr across droplet replacement. The
        # create-time droplet_id assignment silently leaves it unassigned
        # (observed 2027-01-02), so create then assign via the actions API.
        local rip=$(api POST /reserved_ips "{\"region\":\"$r\"}" 2>/dev/null \
                    | python3 -c 'import sys,json; print(json.load(sys.stdin)["reserved_ip"]["ip"])' 2>/dev/null)
        if [ -n "$rip" ]; then
            api POST "/reserved_ips/$rip/actions" "{\"type\":\"assign\",\"droplet_id\":$id}" >/dev/null 2>&1 \
                && echo "  reserved IP: $rip (assigned)" \
                || echo "  reserved IP: $rip (assignment FAILED — pinning dynamic $ip)"
        else
            echo "  (no reserved IP; pinning dynamic $ip)"
        fi
    done
    echo "standing fleet up. 'pin' next, then 'env'."
}

standing_ids() {
    api GET "/droplets?tag_name=$TAG&per_page=100" | python3 -c 'import sys,json
for d in json.load(sys.stdin)["droplets"]:
    print(d["id"], d["name"], d["networks"]["v4"][0]["ip_address"])'
}

reserved_for() { # droplet id -> reserved ip (empty if none)
    api GET /reserved_ips | python3 -c 'import sys,json
for r in json.load(sys.stdin)["reserved_ips"]:
    d = r.get("droplet")
    if d and d["id"] == '"$1"': print(r["ip"])'
}

each_node() { # fn — run fn(ip) for every standing node (by current droplet ip)
    while read -r id name ip; do
        echo "== $name ($ip)"
        "$1" "$ip"
    done <<< "$(standing_ids)"
}

pin_one() { # ip — deterministic content: same bytes on every node -> same CID
  $SSH root@$1 'yes "c-ipfs standing rendezvous v1" | head -c 262144 > /root/rendezvous.bin
CID=$(curl -fsS -X POST -F "file=@/root/rendezvous.bin" "http://127.0.0.1:5011/api/v0/add?pin=true" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d[\"Hash\"] if isinstance(d,list) else d.get(\"Hash\",\"\"))")
echo "pinned $CID"' 2>/dev/null
}

cmd_pin() { each_node pin_one; }

status_one() { # ip
    $SSH root@$1 'curl -fsS --max-time 10 -X POST http://127.0.0.1:5011/api/v0/version; echo; ss -tln | grep -cE ":4001|:7777"' 2>/dev/null
}
cmd_status() { each_node status_one; }

cmd_env() { # emit test/mmr-fleet.env
    local peers=() relays=() cid="" ver=""
    while read -r id name ip; do
        local pubip=$(reserved_for "$id")
        [ -n "$pubip" ] || pubip=$ip
        local pid=$($SSH root@$ip 'curl -fsS --max-time 10 -X POST http://127.0.0.1:5011/api/v0/id' 2>/dev/null | python3 -c 'import sys,json; print(json.load(sys.stdin)["ID"])')
        [ -n "$pid" ] || die "no peer id from $name ($ip) — is the daemon up?"
        peers+=("/ip4/$pubip/tcp/4001/p2p/$pid")
        relays+=("ws://$pubip:7777")
        [ -z "$cid" ] && cid=$($SSH root@$ip 'curl -fsS -X POST -F "file=@/root/rendezvous.bin" "http://127.0.0.1:5011/api/v0/add?pin=true" 2>/dev/null' | python3 -c 'import sys,json; d=json.load(sys.stdin); print(d["Hash"] if isinstance(d,list) else d.get("Hash",""))')
        ver=$($SSH root@$ip 'curl -fsS --max-time 10 -X POST http://127.0.0.1:5011/api/v0/version' 2>/dev/null | python3 -c 'import sys,json; print(json.load(sys.stdin).get("Version",""))')
    done <<< "$(standing_ids)"
    [ -n "$cid" ] || die "could not determine rendezvous CID (run 'pin' first)"
    cat > test/mmr-fleet.env <<EOF
# Standing MM/R rendezvous fleet — generated by scripts/do-standing.sh env.
# CI (mmr-rendezvous workflow) and local MM tests read this. Nodes are
# tagged "standing" (never touched by do-fleet.sh). To refresh after
# re-creating nodes: do-standing.sh pin && do-standing.sh env
MMR_STANDING_VERSION="$ver"
MMR_STANDING_PEERS="$(IFS=,; echo "${peers[*]}")"
MMR_STANDING_RELAYS="$(IFS=,; echo "${relays[*]}")"
MMR_STANDING_CID="$cid"
EOF
    echo "wrote test/mmr-fleet.env:"
    cat test/mmr-fleet.env
}

cmd_down() {
    while read -r id name ip; do
        echo "destroying $name ($id)"
        api DELETE "/droplets/$id" >/dev/null || true
    done <<< "$(standing_ids)"
    api GET /reserved_ips | python3 -c 'import sys,json
for r in json.load(sys.stdin)["reserved_ips"]:
    if r["region"]["slug"]: print(r["ip"])' 2>/dev/null | while read -r rip; do
        echo "releasing reserved IP $rip"
        api DELETE "/reserved_ips/$rip" >/dev/null || true
    done
    rm -f test/mmr-fleet.env
    echo "standing fleet down."
}

case "${1:-}" in
    up)     cmd_up "${2:-3}" "${3:-ams3,nyc1,sgp1}" ;;
    pin)    cmd_pin ;;
    env)    cmd_env ;;
    status) cmd_status ;;
    down)   cmd_down ;;
    *) grep '^#' "$0" | sed 's/^# \{0,1\}//' | head -20; exit 2 ;;
esac
