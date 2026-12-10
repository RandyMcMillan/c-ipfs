#!/bin/bash
# ignore any user ~/.curlrc — gates must see stock curl behavior (a curlrc
# UA disguise gets 403d by kubo's CSRF guard; observed on the M1)
export CURL_HOME=${CURL_HOME:-/nonexistent}
curl() { command curl --disable "$@"; }
# do-nat-test.sh — real-NAT DCUtR test on DigitalOcean droplets (#24).
#
# Topology (the true two-network run docs/TESTING_REAL_NAT.md calls for):
#
#   droplet A (relay, public)     droplet B (dialer, public, kubo)
#     helia circuit relay    <------ kubo swarm connect (PUBLIC addr,
#            ^                      holepunch gate passes for real)
#            | autorelay RESERVE
#   this machine (client, behind home NAT)
#
# The client's autorelay reservation traverses the home NAT to the public
# relay; kubo on droplet B dials the circuit addr; c-ipfs auto-triggers
# DCUtR; both sides simultaneously dial — kubo punches INTO the home NAT
# (the real hole-punch test), c-ipfs punches to kubo's public addr.
#
# Subcommands (state kept in /tmp/do-nat-test.env):
#   create     create relay+dialer droplets (needs TOKEN env; ~$0.01/hr each)
#   provision  install node+helia on relay, kubo on dialer (~5 min)
#   run        relay up, local client, kubo dial — prints the banners
#   destroy    delete both droplets (ALWAYS run when done)
#
# The droplets use the ssh key registered on the DO account (id 61345287,
# docker/digitalocean_api) — the same key as this machine's default ssh key.
set -euo pipefail

STATE=/tmp/do-nat-test.env
API=https://api.digitalocean.com/v2
SSH="ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new -o ConnectTimeout=10"
REGION=syd1
SIZE=s-1vcpu-512mb-10gb
IMAGE=ubuntu-24-04-x64
SSH_KEY_ID=61345287
REPO_URL=https://github.com/RandyMcMillan/c-ipfs.git
KUBO_VER=0.43.0

die() { echo "ERROR: $1" >&2; exit 1; }

need_token() { [ -n "${TOKEN:-}" ] || die "TOKEN env var not set (DigitalOcean API token)"; }

api() { # api METHOD PATH [JSON]
    local m="$1" p="$2" d="${3:-}"
    if [ -n "$d" ]; then
        curl -sf -X "$m" -H "Content-Type: application/json" \
             -H "Authorization: Bearer $TOKEN" -d "$d" "$API$p"
    else
        curl -sf -X "$m" -H "Authorization: Bearer $TOKEN" "$API$p"
    fi
}

create_one() { # name -> droplet id
    api POST /droplets "{\"name\":\"$1\",\"region\":\"$REGION\",\"size\":\"$SIZE\",\"image\":\"$IMAGE\",\"ssh_keys\":[$SSH_KEY_ID],\"backups\":false,\"ipv6\":true,\"monitoring\":true,\"tags\":[\"c-ipfs\",\"nat-test\"]}" \
        | python3 -c 'import sys,json; print(json.load(sys.stdin)["droplet"]["id"])'
}

droplet_ip() { # id -> public ipv4 (waits for active)
    for i in $(seq 1 60); do
        local j
        j=$(api GET "/droplets/$1" 2>/dev/null || true)
        local st ip
        st=$(echo "$j" | python3 -c 'import sys,json; print(json.load(sys.stdin)["droplet"]["status"])' 2>/dev/null || true)
        ip=$(echo "$j" | python3 -c 'import sys,json
d=json.load(sys.stdin)["droplet"]
n=[x["ip_address"] for x in d["networks"]["v4"] if x["type"]=="public"]
print(n[0] if n else "")' 2>/dev/null || true)
        if [ "$st" = "active" ] && [ -n "$ip" ]; then
            echo "$ip"
            return 0
        fi
        sleep 5
    done
    return 1
}

case "${1:-}" in
create)
    need_token
    echo "== creating droplets ($REGION, $SIZE, $IMAGE) =="
    RELAY_ID=$(create_one c-ipfs-nat-relay)
    DIALER_ID=$(create_one c-ipfs-nat-dialer)
    echo "relay id:  $RELAY_ID"
    echo "dialer id: $DIALER_ID"
    echo "== waiting for active =="
    RELAY_IP=$(droplet_ip "$RELAY_ID") || die "relay never became active"
    DIALER_IP=$(droplet_ip "$DIALER_ID") || die "dialer never became active"
    printf 'RELAY_ID=%s\nDIALER_ID=%s\nRELAY_IP=%s\nDIALER_IP=%s\n' \
        "$RELAY_ID" "$DIALER_ID" "$RELAY_IP" "$DIALER_IP" > "$STATE"
    echo "relay:  $RELAY_IP"
    echo "dialer: $DIALER_IP"
    echo "state saved to $STATE — next: $0 provision"
    ;;

provision)
    [ -f "$STATE" ] || die "no $STATE — run create first"
    . "$STATE"
    echo "== provisioning relay $RELAY_IP (node22 + helia) =="
    $SSH root@"$RELAY_IP" 'bash -s' <<'EOF'
set -e
export DEBIAN_FRONTEND=noninteractive
APT="apt-get -o DPkg::Lock::Timeout=600"
fallocate -l 2G /swapfile && chmod 600 /swapfile && mkswap /swapfile >/dev/null && swapon /swapfile
$APT update -qq
$APT install -y -qq curl git ca-certificates python3 >/dev/null
curl -fsSL https://deb.nodesource.com/setup_22.x | bash - >/dev/null 2>&1
$APT install -y -qq nodejs >/dev/null
git clone -q --depth 1 https://github.com/RandyMcMillan/c-ipfs.git
cd c-ipfs/helia && npm install --omit=dev --no-audit --no-fund 2>&1 | tail -1
echo RELAY_PROVISIONED
EOF
    echo "== provisioning dialer $DIALER_IP (kubo $KUBO_VER) =="
    $SSH root@"$DIALER_IP" 'bash -s' <<EOF
set -e
export DEBIAN_FRONTEND=noninteractive
APT="apt-get -o DPkg::Lock::Timeout=600"
$APT update -qq
$APT install -y -qq curl git python3 ca-certificates >/dev/null
curl -fsSL https://dist.ipfs.tech/kubo/v${KUBO_VER}/kubo_v${KUBO_VER}_linux-amd64.tar.gz | tar xz
cp kubo/ipfs /usr/local/bin/
git clone -q --depth 1 https://github.com/RandyMcMillan/c-ipfs.git
echo DIALER_PROVISIONED
EOF
    echo "== provision done — next: $0 run =="
    ;;

run)
    [ -f "$STATE" ] || die "no $STATE — run create first"
    . "$STATE"
    echo "== starting relay on $RELAY_IP =="
    $SSH root@"$RELAY_IP" 'cd c-ipfs && (pkill -f "nat-test.sh relay" 2>/dev/null; true) && nohup ./scripts/nat-test.sh relay > /tmp/relay.log 2>&1 & sleep 8; grep -a "headless relay running" /tmp/relay.log >/dev/null && echo RELAY_UP || (echo RELAY_FAILED; tail -5 /tmp/relay.log; exit 1)'
    echo "== starting local client (autorelay via $RELAY_IP) =="
    ( for p in 4721 4722 4723; do lsof -ti tcp:$p 2>/dev/null | xargs kill -9 2>/dev/null; done ) || true
    ./scripts/nat-test.sh client "$RELAY_IP" > /tmp/do_nat_client.log 2>&1 &
    CLIENT_PID=$!
    trap 'kill -9 $CLIENT_PID 2>/dev/null || true' EXIT
    echo "   waiting for the reservation..."
    ok=""
    for i in $(seq 1 60); do
        R=$(curl -s -m 5 "http://$RELAY_IP:4713/api/relay" 2>/dev/null | python3 -c 'import sys,json; print(json.load(sys.stdin).get("reservations",0))' 2>/dev/null || echo 0)
        [ "$R" != "0" ] && [ -n "$R" ] && { ok=1; break; }
        sleep 2
    done
    [ -n "$ok" ] || die "client never reserved (see /tmp/do_nat_client.log)"
    echo "   RESERVED on the public relay (reservations=$R)"
    grep -a 'peer id:\|CIRCUIT_ADDR' /tmp/do_nat_client.log | head -2
    echo "== dialing from kubo on $DIALER_IP (PUBLIC addr) =="
    $SSH root@"$DIALER_IP" "cd c-ipfs && KUBO=/usr/local/bin/ipfs PUBLIC=1 ./scripts/nat-test.sh dial $RELAY_IP > /tmp/dial.log 2>&1; echo dial rc=\$?; grep -a 'connect .* success\|UPGRADED\|hole punch\|still relayed\|Pong\|RELAYED PATH OK\|direct' /tmp/dial.log | head -10"
    echo "== client-side DCUtR view =="
    grep -a 'hole punch\|DCUtR SUCCESS' /tmp/do_nat_client.log | head -3 || echo "(no client-side punch lines yet)"
    echo
    echo "== test complete — run '$0 destroy' to delete the droplets =="
    ;;

destroy)
    need_token
    [ -f "$STATE" ] || die "no $STATE"
    . "$STATE"
    echo "== deleting droplets $RELAY_ID $DIALER_ID =="
    api DELETE "/droplets/$RELAY_ID" >/dev/null 2>&1 || echo "relay delete failed (already gone?)"
    api DELETE "/droplets/$DIALER_ID" >/dev/null 2>&1 || echo "dialer delete failed (already gone?)"
    rm -f "$STATE"
    echo "destroyed."
    ;;

dialtest)
    # Ephemeral kubo dialer against an EXISTING relay + reserved client:
    #   ./scripts/do-nat-test.sh dialtest <CIRCUIT_ADDR>
    # Creates one droplet, installs kubo, dials the full circuit multiaddr
    # (c-ipfs relay or helia — no relay API discovery needed), destroys the
    # droplet. Used by .github/workflows/nat-dcutr.yml against the
    # persistent node (scripts/do-public-node.sh).
    need_token
    CIRCUIT="${2:-}"
    [ -n "$CIRCUIT" ] || die "usage: $0 dialtest <CIRCUIT_ADDR>"
    echo "== creating ephemeral dialer =="
    DT_ID=$(create_one c-ipfs-nat-dialtest)
    cleanup() {
        echo "== deleting dialer $DT_ID =="
        api DELETE "/droplets/$DT_ID" >/dev/null 2>&1 || true
    }
    trap cleanup EXIT
    DT_IP=$(droplet_ip "$DT_ID") || die "dialer never became active"
    echo "dialer: $DT_IP"
    # DO reports "active" when the VM is allocated, ~15-30s before sshd
    # accepts connections — poll until SSH answers instead of failing on
    # "Connection refused" (observed in Real-NAT DCUtR run 48658822004).
    ssh_ready=0
    for _ in $(seq 1 36); do
        if $SSH root@"$DT_IP" true 2>/dev/null; then
            ssh_ready=1
            break
        fi
        sleep 5
    done
    [ "$ssh_ready" = "1" ] || die "dialer $DT_IP never accepted SSH"
    $SSH root@"$DT_IP" 'bash -s' <<EOF
set -e
export DEBIAN_FRONTEND=noninteractive
APT="apt-get -o DPkg::Lock::Timeout=600"
\$APT update -qq
\$APT install -y -qq curl git python3 ca-certificates >/dev/null
curl -fSL --retry 3 -o kubo.tar.gz https://github.com/ipfs/kubo/releases/download/v${KUBO_VER}/kubo_v${KUBO_VER}_linux-amd64.tar.gz
tar xzf kubo.tar.gz && cp kubo/ipfs /usr/local/bin/
git clone -q --depth 1 $REPO_URL
EOF
    echo "== kubo dial: $CIRCUIT =="
    $SSH root@"$DT_IP" "cd c-ipfs && KUBO=/usr/local/bin/ipfs PUBLIC=1 ./scripts/nat-test.sh dial '$CIRCUIT' > /tmp/dial.log 2>&1; echo dial rc=\$?; grep -a 'connect .* success\|UPGRADED\|hole punch\|still relayed\|RELAYED PATH OK\|Pong' /tmp/dial.log | head -8; grep -aq 'UPGRADED TO DIRECT' /tmp/dial.log" < /dev/null
    ;;

*)
    sed -n '2,30p' "$0"
    exit 1
    ;;
esac
