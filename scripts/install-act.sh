#!/usr/bin/env bash
# Cross-platform act (nektos/act — local GitHub Actions runner) installer.
#
#   ./scripts/install-act.sh          # latest release -> /usr/local/bin
#   PREFIX=$HOME ./scripts/install-act.sh   # unprivileged prefix
#   ACT_VERSION=0.2.70 ./scripts/install-act.sh   # pin
#
# Prefers a direct binary download (no gh, no package manager); falls back
# to `gh extension install nektos/gh-act` when gh is present and no
# prebuilt matches. Platforms: macOS arm64/x86_64, Linux
# x86_64/aarch64 (glibc).
set -euo pipefail

PREFIX="${PREFIX:-/usr/local/bin}"
mkdir -p "$PREFIX"

os=$(uname -s)
arch=$(uname -m)
case "$os-$arch" in
    Darwin-arm64)        asset=act_Darwin_arm64.tar.gz ;;
    Darwin-x86_64)       asset=act_Darwin_x86_64.tar.gz ;;
    Linux-x86_64)        asset=act_Linux_x86_64.tar.gz ;;
    Linux-aarch64|Linux-arm64) asset=act_Linux_arm64.tar.gz ;;
    *)
        if command -v gh >/dev/null 2>&1; then
            echo "no prebuilt act for $os-$arch — installing via gh extension"
            gh extension install nektos/gh-act
            exit 0
        fi
        echo "error: no prebuilt act for $os-$arch and gh not found" >&2
        exit 1
        ;;
esac

if [ -n "${ACT_VERSION:-}" ]; then
    tag="v${ACT_VERSION#v}"
else
    # herestring, not a pipe: the reader closes early and the writer dies
    # on SIGPIPE under pipefail
    REL_JSON=$(curl -fsSL --max-time 15 "https://api.github.com/repos/nektos/act/releases/latest")
    tag=$(awk -F'"' '/"tag_name"/ {print $4; exit}' <<< "$REL_JSON")
fi
[ -n "$tag" ] || { echo "error: could not resolve act release" >&2; exit 1; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL --max-time 300 -o "$tmp/$asset" \
    "https://github.com/nektos/act/releases/download/$tag/$asset"
tar -xzf "$tmp/$asset" -C "$tmp" act
install -m 755 "$tmp/act" "$PREFIX/act"
echo "installed act $("$PREFIX/act" --version | head -1) -> $PREFIX/act"
