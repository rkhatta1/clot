#!/bin/sh
# Build dist/clot on Ubuntu 24.04 and its relatives (Pop!_OS, Mint 22, ...).
set -eu
cd "$(dirname "$0")/.."
ROOT=$PWD
VERSION=0.0.19
case "$(uname -m)" in
    x86_64) arch=x86_64 hash=1ed9c1a22f26a5de04901a0cd2ac4e5dc86fc74dc1151231d30cc01f88a1b9c8 ;;
    aarch64) arch=arm64 hash=248d179c4d42c238a05ab8508b5de2c9ee32782290532274e8056393e46d1e90 ;;
    *) echo "Unsupported CPU." >&2; exit 1 ;;
esac
need="clang lld pkg-config libglib2.0-dev libpipewire-0.3-dev libavcodec-dev libavformat-dev libavutil-dev libegl-dev libgles-dev linux-libc-dev"
if ! command -v clang >/dev/null || ! command -v ld.lld >/dev/null ||
    ! pkg-config --exists libpipewire-0.3 gio-unix-2.0 libavcodec libavformat libavutil egl glesv2; then
    printf 'Install the build packages first:\n  sudo apt install %s\n' "$need" >&2
    exit 1
fi
BLOOD=${BLOOD:-$ROOT/.tools/blood-$VERSION/blood}
if [ ! -x "$BLOOD" ]; then
    # Pinned compiler, checked before it runs, kept inside this checkout.
    mkdir -p .tools .build
    tmp=$(mktemp -d .build/blood.XXXXXX)
    curl -fsSL --proto '=https' --retry 2 -o "$tmp/blood.tar.gz" \
        "https://github.com/anomalyco/blood/releases/download/v$VERSION/blood-$VERSION-linux-$arch.tar.gz"
    echo "$hash  $tmp/blood.tar.gz" | sha256sum -c --quiet
    mkdir "$tmp/blood" && tar -xzf "$tmp/blood.tar.gz" -C "$tmp/blood"
    mv "$tmp/blood" ".tools/blood-$VERSION"
    rm -r "$tmp"
fi
mkdir -p .build/home dist
export BLOOD_CC="$ROOT/scripts/cc-linux.sh" BLOOD_CPU=generic HOME="$ROOT/.build/home"
cd src
[ "${1:-}" = test ] && { "$BLOOD" test; exit; }
"$BLOOD" build -o ../dist/clot
ls -l ../dist/clot
