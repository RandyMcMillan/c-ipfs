#!/bin/bash
# gh-runner-setup.sh — register/start local macOS self-hosted runners for
# opt-in CI (`gh workflow run ci.yml -f selfhosted_m1=true -f selfhosted_intel=true`).
#
#   scripts/gh-runner-setup.sh all      # M1 (arm64) + Intel (x86_64) over SSH
#   scripts/gh-runner-setup.sh m1       # DeepSpaceM1.local only
#   scripts/gh-runner-setup.sh intel    # DeepSpaceX86.local only
#   scripts/gh-runner-setup.sh local    # this Mac (arch auto-detected)
#
# Uses the local `gh` CLI's auth to mint a short-lived repo registration
# token; the token is written to a 0600 file on the target host (never in
# process argv or logs) and deleted right after config.sh runs.
set -euo pipefail

REPO=${GH_RUNNER_REPO:-RandyMcMillan/c-ipfs}
M1_SSH=${M1_SSH:-git@DeepSpaceM1.local}
INTEL_SSH=${INTEL_SSH:-git@DeepSpaceX86.local}

die() { echo "ERROR: $1" >&2; exit 1; }
command -v gh >/dev/null 2>&1 || die "gh CLI is required"
command -v curl >/dev/null 2>&1 || die "curl is required"

runner_json() {
    gh api "repos/$REPO/actions/runners?per_page=100"
}

remote_bootstrap() {
    set -euo pipefail
    ver="$1"; arch="$2"; url="$3"; sha="$4"; name="$5"; label="$6"; repo="$7"
    token_file="$HOME/.c-ipfs-runner/.reg-token"
    tmp=""
    cleanup() {
        rm -f "$token_file"
        [ -n "$tmp" ] && rm -rf "$tmp"
    }
    trap cleanup EXIT

    host_arch=$(uname -m)
    [ "$host_arch" = "$arch" ] || { echo "ERROR: host arch $host_arch != $arch" >&2; exit 1; }
    for tool in git curl python3 shasum; do
        command -v "$tool" >/dev/null 2>&1 || { echo "ERROR: $tool missing (install Xcode CLT: xcode-select --install)" >&2; exit 1; }
    done
    if ! command -v brew >/dev/null 2>&1; then
        for b in /opt/homebrew/bin/brew /usr/local/bin/brew; do
            [ -x "$b" ] && eval "$("$b" shellenv)" && break
        done
    fi
    command -v brew >/dev/null 2>&1 || { echo "ERROR: Homebrew missing — install https://brew.sh first" >&2; exit 1; }

    dir="$HOME/actions-runner-c-ipfs"
    mkdir -p "$dir"
    cd "$dir"
    if [ -f .runner ]; then
        ./svc.sh stop >/dev/null 2>&1 || true
    fi
    tmp=$(mktemp -d)
    curl -fsSL --retry 3 -o "$tmp/runner.tar.gz" "$url"
    echo "$sha  $tmp/runner.tar.gz" | shasum -a 256 -c -
    tar -xzf "$tmp/runner.tar.gz" -C "$dir"

    token=$(cat "$token_file")
    ./config.sh --unattended --url "https://github.com/$repo" --token "$token" \
        --name "$name" --labels "$label" --work _work --replace >/dev/null
    rm -f "$token_file"
    if ./svc.sh install >/dev/null 2>&1 && ./svc.sh start >/dev/null 2>&1; then
        echo "  started via launchd (./svc.sh)"
    else
        echo "  launchd unavailable in this session; starting detached ./run.sh (logs: $dir/runner.log)"
        nohup ./run.sh > "$dir/runner.log" 2>&1 < /dev/null &
    fi
    echo "  configured $name ($label) in $dir"
}

emit_remote_bootstrap() {
    declare -f remote_bootstrap
    printf 'remote_bootstrap "$@"\n'
}

setup_host() { # ssh_target|local label arch runner_name
    local target="$1" label="$2" arch="$3" name="$4"
    echo "== $name ($label / osx-$arch) on ${target:-localhost}"

    local rel ver url sha
    rel=$(gh api repos/actions/runner/releases/latest)
    read -r ver url sha < <(python3 -c '
import sys, json
d = json.load(sys.stdin)
arch = sys.argv[1]
asset_arch = {"x86_64": "x64"}.get(arch, arch)
ver = d["tag_name"].removeprefix("v")
for a in d["assets"]:
    if a["name"] == f"actions-runner-osx-{asset_arch}-{ver}.tar.gz":
        digest = (a.get("digest") or "").removeprefix("sha256:")
        if not digest:
            sys.exit(f"release asset {a['name']} has no sha256 digest")
        print(ver, a["browser_download_url"], digest)
        break
else:
    sys.exit("osx asset not found in actions/runner release")
' "$arch" <<< "$rel")
    [ -n "$ver" ] && [ -n "$url" ] && [ -n "$sha" ] || die "could not resolve actions/runner osx-$arch tarball + sha256"

    local token
    token=$(gh api -X POST "repos/$REPO/actions/runners/registration-token" --jq .token)
    [ -n "$token" ] || die "failed to mint runner registration token"

    if [ "$target" = "local" ]; then
        (umask 077; mkdir -p "$HOME/.c-ipfs-runner"; printf '%s' "$token" > "$HOME/.c-ipfs-runner/.reg-token")
        emit_remote_bootstrap | bash -s -- "$ver" "$arch" "$url" "$sha" "$name" "$label" "$REPO"
    else
        ssh -o BatchMode=yes -o ConnectTimeout=10 "$target" \
            'umask 077; mkdir -p "$HOME/.c-ipfs-runner" && cat > "$HOME/.c-ipfs-runner/.reg-token"' <<< "$token"
        # Non-interactive `ssh host bash -s` does not source M1's noisy .bashrc.
        emit_remote_bootstrap | ssh -o BatchMode=yes "$target" \
            bash -s -- "$ver" "$arch" "$url" "$sha" "$name" "$label" "$REPO"
    fi
}

wait_online() { # runner_name
    local name="$1" st=""
    for _ in $(seq 1 15); do
        st=$(runner_json | python3 -c '
import sys, json
name = sys.argv[1]
for r in json.load(sys.stdin).get("runners", []):
    if r["name"] == name:
        print(r["status"])
        break
' "$name")
        if [ "$st" = "online" ]; then
            echo "  $name is online"
            return 0
        fi
        sleep 2
    done
    echo "  WARNING: $name did not report online within 30s (check ~/actions-runner-c-ipfs/runner.log)" >&2
    return 1
}

case "${1:-all}" in
    m1)
        setup_host "$M1_SSH" "m1" "arm64" "DeepSpaceM1-c-ipfs"
        wait_online "DeepSpaceM1-c-ipfs"
        ;;
    intel)
        setup_host "$INTEL_SSH" "intel" "x86_64" "DeepSpaceX86-c-ipfs"
        wait_online "DeepSpaceX86-c-ipfs"
        ;;
    local)
        arch=$(uname -m)
        [ "$arch" = "arm64" ] && label="m1" || label="intel"
        setup_host "local" "$label" "$arch" "$(hostname -s)-c-ipfs"
        wait_online "$(hostname -s)-c-ipfs"
        ;;
    all)
        setup_host "$M1_SSH" "m1" "arm64" "DeepSpaceM1-c-ipfs"
        setup_host "$INTEL_SSH" "intel" "x86_64" "DeepSpaceX86-c-ipfs"
        wait_online "DeepSpaceM1-c-ipfs"
        wait_online "DeepSpaceX86-c-ipfs"
        ;;
    *)
        sed -n '2,13p' "$0"
        exit 1
        ;;
esac

echo "Trigger with:"
echo "  gh workflow run ci.yml -f selfhosted_m1=true -f selfhosted_intel=true"
