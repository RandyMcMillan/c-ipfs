#!/bin/bash
# do-fleet.sh — multi-region c-ipfs fleet for wide-matrix testing (MM/MR).
#
# Spins DigitalOcean droplets across regions running the LATEST RELEASED
# c-ipfs with the nostr relay enabled — the soak/scale vehicle for the
# relay-swarm plan (docs/PLAN_RELAY_SWARM.md) and the pool's maturity
# evidence. Droplets are the state of record (tagged "fleet"); the local
# state file is just a convenience.
#
#   do-fleet.sh regions [size]     # list DO regions + support for SIZE
#   do-fleet.sh up                 # 1 droplet in each of the 11 s-1vcpu-1gb regions
#   do-fleet.sh up all [regions]   # 1 droplet in each listed region
#   do-fleet.sh up 3 "syd1,fra1"   # create N droplets, regions round-robin
#   do-fleet.sh deploy             # install latest release + relay on each
#   do-fleet.sh status             # list fleet members (from the DO API)
#   do-fleet.sh run SCRIPT [ARGS]  # scp + run a script on every member
#   do-fleet.sh ip                 # print member IPs (for MM_PEER_ADDR)
#   do-fleet.sh down               # destroy the whole fleet (asks first)
#
# Needs: TOKEN env (DigitalOcean API token), the account's registered ssh
# key reachable as the default key (id 61345287). Cost guard: s-1vcpu-1gb
# default, tagged, `down` destroys by tag.
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
set -euo pipefail

STATE=${FLEET_STATE:-/tmp/do-fleet.env}
API=https://api.digitalocean.com/v2
# Ephemeral burst droplets get recycled DO IPv4s within minutes; never pin
# their host keys in ~/.ssh/known_hosts (stale keys block reprovisioned IPs).
SSH="ssh -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no -o ConnectTimeout=10"
SCP="scp -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no"
SIZE=${FLEET_SIZE:-s-1vcpu-1gb}
IMAGE=ubuntu-24-04-x64
SSH_KEY_ID=${FLEET_SSH_KEY_ID:-61345287}
# Available regions offering s-1vcpu-1gb (verified via GET /v2/regions 2026-12-12).
# sfo3, atl1, ric1, mkc1, mem1 do not offer s-1vcpu-1gb (use FLEET_SIZE=s-1vcpu-2gb).
REGIONS_DEFAULT="nyc1,nyc2,nyc3,sfo2,tor1,lon1,ams3,fra1,syd1,sgp1,blr1"

die() { echo "ERROR: $1" >&2; exit 1; }
need_token() { [ -n "${TOKEN:-}" ] || die "TOKEN env var not set (DigitalOcean API token)"; }

api() { # api METHOD PATH [JSON] — surfaces DO's {"message":...} on HTTP errors
    local m="$1" p="$2" d="${3:-}" body rc=0
    if [ -n "$d" ]; then
        body=$(curl -sS -w '\n%{http_code}' -X "$m" -H "Content-Type: application/json" \
             -H "Authorization: Bearer $TOKEN" -d "$d" "$API$p") || rc=$?
    else
        body=$(curl -sS -w '\n%{http_code}' -X "$m" -H "Authorization: Bearer $TOKEN" "$API$p") || rc=$?
    fi
    local code="${body##*$'\n'}"
    local json="${body%$'\n'*}"
    if [ "$rc" -ne 0 ] || [ "${code:0:1}" != "2" ]; then
        echo "do-fleet: $m $p failed (http=$code): $json" >&2
        return 1
    fi
    printf '%s' "$json"
}

# fleet list from the API: "id name region ip status" lines (the state of record)
fleet_ls() {
    api GET "/droplets?tag_name=fleet" | python3 -c '
import sys, json
for d in json.load(sys.stdin)["droplets"]:
    pubs = [x["ip_address"] for x in d["networks"]["v4"] if x["type"] == "public"]
    print(d["id"], d["name"], d["region"]["slug"], pubs[0] if pubs else "-", d["status"])' 2>/dev/null || true
}

droplet_ip() { # id -> public ipv4 (waits for active)
    for i in $(seq 1 60); do
        local j st ip
        j=$(api GET "/droplets/$1" 2>/dev/null || true)
        st=$(echo "$j" | python3 -c 'import sys,json; print(json.load(sys.stdin)["droplet"]["status"])' 2>/dev/null || true)
        ip=$(echo "$j" | python3 -c 'import sys,json
d=json.load(sys.stdin)["droplet"]
n=[x["ip_address"] for x in d["networks"]["v4"] if x["type"]=="public"]
print(n[0] if n else "")' 2>/dev/null || true)
        if [ "$st" = "active" ] && [ -n "$ip" ]; then echo "$ip"; return 0; fi
        sleep 5
    done
    return 1
}

create_one() { # name region -> droplet id
    api POST /droplets "{\"name\":\"$1\",\"region\":\"$2\",\"size\":\"$SIZE\",\"image\":\"$IMAGE\",\"ssh_keys\":[$SSH_KEY_ID],\"backups\":false,\"ipv6\":true,\"monitoring\":true,\"tags\":[\"c-ipfs\",\"fleet\"]}" \
        | python3 -c 'import sys,json; print(json.load(sys.stdin)["droplet"]["id"])'
}

latest_ver() { # -> 0.X.Y (from the GitHub latest release)
    local rel_json tag
    rel_json=$(curl -fsSL --max-time 15 "https://api.github.com/repos/RandyMcMillan/c-ipfs/releases/latest")
    tag=$(awk -F'"' '/"tag_name"/ {print $4; exit}' <<< "$rel_json")
    echo "${tag#v}"
}

wait_ssh() { # ip — DO reports "active" before cloud-init finishes starting sshd
    local ip="$1" i
    for i in $(seq 1 36); do
        if $SSH "root@$ip" true </dev/null >/dev/null 2>&1; then
            return 0
        fi
        sleep 5
    done
    die "ssh to $ip not ready after 180s"
}

provision() { # ip — install latest release + relay-enabled config + systemd
    local ip="$1" ver
    wait_ssh "$ip"
    ver=$(latest_ver)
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
python3 - "$ver" <<'PY'
import json, sys
p = "/root/.c-ipfs/config"
c = json.load(open(p))
c["Bootstrap"] = []
c["Nostr"] = {"Relay": {"Enabled": True, "Port": 7777}}
json.dump(c, open(p, "w"))
PY
cat > /etc/systemd/system/c-ipfs.service <<'UNIT'
[Unit]
Description=c-ipfs fleet node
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
ss -tln | grep -E "4001|7777" | head -2
REMOTE
}

case "${1:-}" in
up)
    need_token
    regions="${3:-$REGIONS_DEFAULT}"
    if [ -z "${2:-}" ] || [ "${2:-}" = "all" ]; then
        n=$(awk -F, '{print NF}' <<< "$regions")
    else
        n="$2"
    fi
    [[ "$n" =~ ^[1-9][0-9]*$ ]] || die "count must be a positive integer or 'all'"
    nregions=$(awk -F, '{print NF}' <<< "$regions")
    ts=$(date +%s)
    : > "$STATE"
    for i in $(seq 1 "$n"); do
        r=$(echo "$regions" | cut -d, -f $(( (i - 1) % nregions + 1 )))
        name="c-ipfs-fleet-${ts}-$i"
        echo "creating $name in $r ..."
        id=$(create_one "$name" "$r")
        echo "$id $name $r -" >> "$STATE"
    done
    tmp_state="${STATE}.tmp.$$"
    : > "$tmp_state"
    while read -r id name r _; do
        ip=$(droplet_ip "$id") || die "timed out waiting for $name ($id) in $r"
        echo "$id $name $r $ip" >> "$tmp_state"
        echo "  $name ($r) -> $ip"
    done < "$STATE"
    mv "$tmp_state" "$STATE"
    echo "fleet up: $(wc -l < "$STATE" | tr -d ' ') member(s). 'deploy' next."
    ;;
regions)
    need_token
    size="${2:-$SIZE}"
    api GET "/regions?per_page=200" | python3 -c '
import sys, json
size = sys.argv[1]
default = set(sys.argv[2].split(","))
rows = json.load(sys.stdin)["regions"]
print("%-6s %-9s %-15s %-11s %s" % ("SLUG", "AVAILABLE", size, "IN-DEFAULT", "NAME"))
for r in sorted(rows, key=lambda x: x["slug"]):
    slug = r["slug"]
    avail = str(r["available"])
    has = str(size in r.get("sizes", []))
    mark = "yes" if slug in default else "-"
    print("%-6s %-9s %-15s %-11s %s" % (slug, avail, has, mark, r["name"]))
' "$size" "$REGIONS_DEFAULT"
    ;;
deploy)
    [ -s "$STATE" ] || die "no fleet state ($STATE) — run 'up' first (or use 'status')"
    while read -r _id _name _r ip; do
        echo "== provisioning $ip"
        provision "$ip"
    done < "$STATE"
    ;;
status)
    need_token
    fleet_ls | awk '{printf "%-8s %-28s %-6s %-16s %s\n", $1, $2, $3, $4, $5}'
    ;;
ip)
    if [ -s "$STATE" ]; then awk '{print $4}' "$STATE"; else need_token; fleet_ls | awk '{print $4}'; fi
    ;;
run)
    script="${2:?usage: do-fleet.sh run <script> [args...]}"
    [ -s "$STATE" ] || die "no fleet state ($STATE)"
    [ -f "$script" ] || die "script not found: $script"
    while read -r _id _name _r ip; do
        echo "== $ip: $script ${*:3}"
        wait_ssh "$ip"
        $SCP "$script" "root@$ip:/tmp/fleet-run.sh" >/dev/null
        $SSH "root@$ip" bash /tmp/fleet-run.sh "${@:3}" </dev/null || echo "  (rc=$? on $ip)"
    done < "$STATE"
    ;;
down)
    need_token
    ids=$(fleet_ls | awk '{print $1}')
    [ -n "$ids" ] || { echo "fleet empty"; exit 0; }
    echo "destroying fleet:"; fleet_ls
    read -r -p "confirm [yes]: " a
    [ "$a" = "yes" ] || { echo "aborted"; exit 1; }
    for id in $ids; do api DELETE "/droplets/$id" || true; done
    rm -f "$STATE"
    echo "fleet down"
    ;;
*)
    sed -n '2,22p' "$0"
    exit 1
    ;;
esac
