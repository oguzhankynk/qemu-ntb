#!/bin/bash
# Downloads a prebuilt bundle from the GitHub release and unpacks it into
# this checkout: QEMU with qntb, the guest kernel and initramfs, the driver
# and a kit to build modules for that kernel. Then scripts/demo.sh and the
# QEMU-device tests run without building anything.
# Usage: scripts/get-prebuilt.sh [version]          (default: 1.2.0)
#        scripts/get-prebuilt.sh --file <bundle.tar.xz>
# Needs x86-64 Linux with glibc 2.35 or later, and glib, pixman and slirp
# (Debian/Ubuntu: libglib2.0-0 libpixman-1-0 libslirp0), curl and xz.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REPO=oguzhankynk/qemu-ntb
if [ "${1:-}" = --file ]; then
    F="${2:?bundle file}"
else
    VER="${1:-1.2.0}"
    NAME="qemu-ntb-$VER-x86_64-linux.tar.xz"
    URL="https://github.com/$REPO/releases/download/v$VER/$NAME"
    mkdir -p "$ROOT/out"
    F="$ROOT/out/$NAME"
    curl -fL --retry 3 -o "$F" "$URL"
    curl -fsL --retry 3 -o "$F.sha256" "$URL.sha256"
    ( cd "$ROOT/out" && sha256sum -c --quiet "$NAME.sha256" ) ||
        { echo "checksum mismatch: $F" >&2; exit 1; }
fi
tar -xJf "$F" -C "$ROOT" --strip-components=1 \
    --exclude='*/LICENSING.md' --exclude='*/LICENSE-*'
cat "$ROOT/PREBUILT"

missing=$(ldd "$ROOT/third_party/install-qntb/bin/qemu-system-x86_64" | grep "not found" || true)
if [ -n "$missing" ]; then
    echo "QEMU needs libraries that are not installed:" >&2
    echo "$missing" >&2
    exit 1
fi
[ -w /dev/kvm ] || echo "note: no access to /dev/kvm; the VMs will run without KVM (slow)" >&2
echo "ready: scripts/demo.sh"
