#!/usr/bin/env bash
# test_dynamic_churn.sh — dynamic-topology shakedown for the MM/MR fleet.
#
# Builds the fleet UP in clusters, tears chunks out mid-flight, and re-verifies
# the mesh after every mutation — pubsub delivery, byte-exact bitswap, and the
# cross-region nostr relay matrix are the functional probes (NEVER journal
# greps: daemon stdout is libc-buffered and journal-flooded, a missing log line
# proves nothing — docs/DEBUGGING.md).
#
# Needs: TOKEN (DigitalOcean API), built ./main/ipfs, run from the repo root.
#
#   bash test/scripts/test_dynamic_churn.sh            # full choreography + teardown
#   KEEP_FLEET=1 bash test/scripts/test_dynamic_churn.sh  # leave the fleet up
#
# Regions come from `scripts/do-fleet.sh regions s-1vcpu-1gb`; each mutation
# creates a fresh batch via do-fleet.sh (droplets tagged "fleet" are the state
# of record). Removals delete specific droplets over the DO API.
#
# VERIFIED 2027-01-02 (run "churn11"): full choreography completes — mesh
# forms after every mutation (peers 2-12 across regions), cross-region
# bitswap byte-exact at every phase, relay matrix green. ONE consistent
# failure: pubsub messages ORIGINATING on a fleet node do not propagate to
# other fleet nodes (an outside-dialed publisher DID deliver earlier the same
# day) — direction/topology-dependent gossipsub forwarding, reproducible.
# Tracked as the shakedown's protocol finding; see PLAN_MMMR_EXPANSION.md.

set -u
cd "$(dirname "$0")/../.."

TOKEN="${TOKEN:-$(security find-generic-password -s digital-ocean-shared-api-key -w 2>/dev/null)}"
[ -n "$TOKEN" ] || { echo "error: TOKEN (DigitalOcean API) not available" >&2; exit 2; }
export TOKEN
IPFS=./main/ipfs
SSH="ssh -n -o BatchMode=yes -o ConnectTimeout=15 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null"
API="http://127.0.0.1:5011/api/v0"
TS=$(date +%s)
FAILURES=0

say()  { printf '\n== %s\n' "$*"; }
ok()   { echo "  ok: $*"; }
bad()  { echo "  FAIL: $*"; FAILURES=$((FAILURES+1)); }
ip_of() { # name -> ip (fleet state file or DO lookup)
  grep "$1" /tmp/do-fleet.env 2>/dev/null | awk '{print $4}' \
    || curl -fsS -H "Authorization: Bearer $TOKEN" "https://api.digitalocean.com/v2/droplets?per_page=200" \
       | python3 -c 'import json,sys
for d in json.load(sys.stdin)["droplets"]:
    if d["name"]=="'"$1"'":
        print(d["networks"]["v4"][0]["ip_address"])'
}

wait_ready() { # ip — poll ssh + version until the node answers
  local ip=$1 n=0
  while [ $n -lt 40 ]; do
    v=$($SSH root@$ip "curl -fsS --max-time 8 -X POST $API/version" 2>/dev/null | python3 -c 'import sys,json;print(json.load(sys.stdin).get("Version",""))' 2>/dev/null)
    [ -n "$v" ] && { ok "node $ip ready (c-ipfs $v)"; return 0; }
    sleep 5; n=$((n+1))
  done
  bad "node $ip never became ready"; return 1
}

fleet_up() { # regions (space separated) -> echoes new "name ip" pairs
  local regs="$1"
  # preflight: the DO API sometimes answers 429/empty right after a burst
  # (e.g. a teardown) — retry instead of failing the whole phase on it
  local tries=0
  while [ $tries -lt 6 ]; do
    if curl -fsS -o /dev/null -H "Authorization: Bearer $TOKEN" "https://api.digitalocean.com/v2/account" 2>/dev/null; then break; fi
    tries=$((tries+1)); echo "  DO API not ready (try $tries/6); sleeping 15s" >&2; sleep 15
  done
  [ $tries -lt 6 ] || { bad "DO API unreachable after 6 tries"; return 1; }
  echo "  fleet up: $regs (this is slow — droplet create + bootstrap each)" >&2
  # do-fleet swallows create failures and exits 0; DO also rate-limits POST
  # /droplets under bursts. Retry up to 3x with 60s backoff, keep the FULL
  # do-fleet log (a tail hides the exact HTTP error when it fails).
  local attempt=0
  : > /tmp/churn-dofleet.log
  while [ $attempt -lt 3 ]; do
    attempt=$((attempt+1))
    if scripts/do-fleet.sh up $(echo "$regs" | wc -w | tr -d ' ') "$(echo $regs | tr ' ' ',')" >> /tmp/churn-dofleet.log 2>&1 \
       && scripts/do-fleet.sh deploy >> /tmp/churn-dofleet.log 2>&1; then
      break
    fi
    echo "  fleet up/deploy attempt $attempt failed; log tail:" >&2
    tail -6 /tmp/churn-dofleet.log >&2
    [ $attempt -lt 3 ] && { echo "  retrying in 60s (DO rate-limit backoff)" >&2; sleep 60; }
  done
  [ $attempt -lt 3 ] || { bad "fleet up/deploy failed after 3 attempts (see /tmp/churn-dofleet.log)"; return 1; }
  # do-fleet's state file is the single source of truth: "id name region ip"
  # lines written by the successful up+deploy above. No API re-lookups.
  awk '$2 ~ /^c-ipfs-fleet-/ && $4 != "-" {print $2, $4}' /tmp/do-fleet.env
}

fleet_rm() { # droplet NAME — delete over the DO API
  local name=$1
  local id=$(curl -fsS -H "Authorization: Bearer $TOKEN" "https://api.digitalocean.com/v2/droplets?per_page=200" \
    | python3 -c 'import json,sys
for d in json.load(sys.stdin)["droplets"]:
    if d["name"]=="'$name'": print(d["id"])')
  [ -n "$id" ] || { bad "no droplet id for $name"; return 1; }
  curl -fsS -o /dev/null -X DELETE -H "Authorization: Bearer $TOKEN" \
    "https://api.digitalocean.com/v2/droplets/$id" || { bad "delete $name ($id) failed"; return 1; }
  ok "removed $name ($id)"
}

wire_into() { # new_ip peer_ip peer_id — connect the newcomer to one mesh peer
  $SSH root@$1 "curl -fsS --max-time 30 -X POST '$API/swarm/connect?arg=/ip4/$2/tcp/4001/p2p/$3'" >/dev/null 2>&1
}

peer_id() { # ip -> peer id
  $SSH root@$1 "curl -fsS --max-time 10 -X POST '$API/id'" 2>/dev/null \
    | python3 -c 'import sys,json;print(json.load(sys.stdin)["ID"])'
}

check_pubsub() { # sub_ip pub_ip — publish with retries, assert delivery
  local sub=$1 pub=$2 topic="churn-$TS" msg="churn-$TS-$(openssl rand -hex 4)"
  $SSH root@$sub "timeout 30 curl -sN -X POST '$API/pubsub/sub?arg=$topic'" </dev/null > /tmp/churn-sub.$$ 2>/dev/null &
  local subpid=$!
  sleep 4
  for i in 1 2 3 4 5; do
    echo "$msg" | $SSH root@$pub "curl -fsS --max-time 10 -X POST '$API/pubsub/pub?arg=$topic' -F 'data=@/dev/stdin'" >/dev/null 2>&1
    sleep 3
    grep -q "$msg" /tmp/churn-sub.$$ && break
  done
  wait $subpid 2>/dev/null
  if grep -q "$msg" /tmp/churn-sub.$$; then
    ok "pubsub $pub -> $sub delivered"
  else
    bad "pubsub $pub -> $sub did NOT deliver"; head -3 /tmp/churn-sub.$$ >&2
  fi
  rm -f /tmp/churn-sub.$$
}

check_bitswap() { # add_ip cat_ip
  local a=$1 b=$2
  local cid=$($SSH root@$a "head -c 262144 /dev/urandom > /tmp/churn-payload; curl -fsS --max-time 60 -X POST -F 'file=@/tmp/churn-payload' '$API/add?pin=true'" 2>/dev/null \
    | python3 -c 'import sys,json; d=json.load(sys.stdin); print(d[0]["Hash"] if isinstance(d,list) else d.get("Hash",""))')
  [ -n "$cid" ] || { bad "bitswap add failed on $a"; return; }
  local sha=$($SSH root@$a "sha256sum /tmp/churn-payload" 2>/dev/null | awk '{print $1}')
  $SSH root@$b "curl -fsS --max-time 90 -X POST '$API/cat?arg=$cid'" 2>/dev/null > /tmp/churn-cat.$$
  local shb=$(sha256sum /tmp/churn-cat.$$ | awk '{print $1}')
  if [ -n "$sha" ] && [ "$sha" = "$shb" ]; then
    ok "bitswap $a -> $b byte-exact (sha256 ${sha:0:16}…)"
  else
    bad "bitswap $a -> $b MISMATCH (add=$sha cat=$shb, cid=$cid)"
  fi
  rm -f /tmp/churn-cat.$$
}

check_relay() { # all node ips — publish to every relay, REQ from one
  local ips=("$@") relays=()
  for ip in "${ips[@]}"; do relays+=(--relay "ws://$ip:7777"); done
  local sk=$(openssl rand -hex 32)
  local content="churn-relay-$TS-$(openssl rand -hex 3)"
  local pub=$($IPFS nostr note --seckey "$sk" --content "$content" --tag t=c-ipfs-ops "${relays[@]}" 2>/dev/null \
    | python3 -c 'import sys,json;print(json.load(sys.stdin)["pubkey"])')
  [ -n "$pub" ] || { bad "relay publish failed (all relays)"; return; }
  sleep 3
  local from=${ips[$((RANDOM % ${#ips[@]}))]}
  if $IPFS nostr req --author "$pub" --kind 1 --limit 5 --relay "ws://$from:7777" 2>/dev/null | grep -q "$content"; then
    ok "relay matrix: published to ${#ips[@]} relays, read back from $from"
  else
    bad "relay matrix: read back from $from failed"
  fi
}

check_phase() { # label node...
  local label=$1; shift
  local ips=("$@")
  local last=${ips[$((${#ips[@]}-1))]}
  say "PHASE $label — ${#ips[@]} node(s): ${ips[*]}"
  local i
  for i in "${!ips[@]}"; do wait_ready "${ips[$i]}"; done
  # mesh sanity: every node reports at least one peer (2-node corner: >=1)
  for ip in "${ips[@]}"; do
    local n=$($SSH root@$ip "curl -fsS --max-time 10 -X POST '$API/swarm/peers'" 2>/dev/null | python3 -c 'import sys,json;print(len(json.load(sys.stdin).get("Peers",[])))' 2>/dev/null)
    [ "${n:-0}" -ge 1 ] && ok "$ip mesh peers: $n" || bad "$ip has no mesh peers"
  done
  check_bitswap "${ips[0]}" "$last"
  check_pubsub "$last" "${ips[0]}"
  check_relay "${ips[@]}"
}

# ---------------------------------------------------------------------------
NODES=()   # parallel array: NAMES then IPS as "name:ip"
add_nodes() { # "r1 r2 r3"
  local pairs=$(fleet_up "$1") || return
  while read -r name ip; do
    [ -n "${ip:-}" ] || continue
    case "$ip" in *.*.*.*) ;; *) bad "malformed fleet entry: $name $ip"; return 1;; esac
    local pid=$(peer_id "$ip")
    # wire newcomer to up to 3 existing peers
    local wired=0
    for entry in "${NODES[@]:-}"; do
      local eip=${entry##*:}
      [ $wired -ge 3 ] && break
      wire_into "$ip" "$eip" "$(peer_id "$eip")" && wired=$((wired+1))
    done
    NODES+=("$name:$ip")
  done <<< "$pairs"
}

rm_nodes() { # count — remove the LAST n nodes (most recent batch)
  local n=$1 i
  for ((i=0; i<n && ${#NODES[@]}>0; i++)); do
    local lasti=$((${#NODES[@]}-1))
    local last=${NODES[$lasti]}
    fleet_rm "${last%%:*}"
    unset "NODES[$lasti]"
  done
}

node_ips() { local o=(); for e in "${NODES[@]:-}"; do o+=("${e##*:}"); done; echo "${o[@]}"; }

# ---------------------------------------------------------------------------
say "CHURN SHAKEDOWN — dynamic MM/MR fleet, $TS"

# P0: seed cluster of 3 (wide spread)
add_nodes "ams3 sgp1 sfo2"
read -ra ips0 <<< "$(node_ips)"; check_phase "P0 seed x3" "${ips0[@]}"

# P1: +3 -> 6
add_nodes "fra1 lon1 blr1"
read -ra ips1 <<< "$(node_ips)"; check_phase "P1 grow +3 (x6)" "${ips1[@]}"

# P2: +3 -> 9
add_nodes "nyc1 nyc2 tor1"
read -ra ips2 <<< "$(node_ips)"; check_phase "P2 grow +3 (x9)" "${ips2[@]}"

# P3: remove 2 -> 7 (mesh must heal)
rm_nodes 2
read -ra ips3 <<< "$(node_ips)"; check_phase "P3 churn -2 (x7)" "${ips3[@]}"

# P4: +3 -> 10
add_nodes "nyc3 sfo3 ams3"
read -ra ips4 <<< "$(node_ips)"; check_phase "P4 grow +3 (x10)" "${ips4[@]}"

# P5: remove 5 -> 5 (heavy churn)
rm_nodes 5
read -ra ips5 <<< "$(node_ips)"; check_phase "P5 churn -5 (x5)" "${ips5[@]}"

# P6: +2 -> 7 (heal again)
add_nodes "fra1 lon1"
read -ra ips6 <<< "$(node_ips)"; check_phase "P6 grow +2 (x7)" "${ips6[@]}"

say "RESULT"
if [ "$FAILURES" -eq 0 ]; then
  echo "  ALL PHASES PASSED — dynamic mesh healed through every churn"
else
  echo "  $FAILURES failure(s) — see FAIL lines above"
fi

if [ "${KEEP_FLEET:-0}" != "1" ]; then
  say "TEARDOWN (by tag — do-fleet's state-file down only covers one batch)"
  curl -fsS -H "Authorization: Bearer $TOKEN" "https://api.digitalocean.com/v2/droplets?tag_name=fleet&per_page=100"     | python3 -c 'import sys,json
for d in json.load(sys.stdin)["droplets"]: print(d["id"], d["name"])'     | while read -r id name; do
        curl -fsS -o /dev/null -w "deleted $name: %{http_code}\n" -X DELETE           -H "Authorization: Bearer $TOKEN" "https://api.digitalocean.com/v2/droplets/$id"
      done
else
  echo "(KEEP_FLEET=1 — fleet left up)"
fi
exit "$FAILURES"
