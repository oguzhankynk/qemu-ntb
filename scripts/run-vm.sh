#!/bin/bash
# Starts a guest VM.
# Usage: scripts/run-vm.sh <name> [socket] [-- extra qemu arguments]
#   (more NTB ends: SOCK2, SOCKS; see below)
#   scripts/run-vm.sh a /tmp/qntb-a.sock
# Console: serial port on stdio (quit: Ctrl-A X).
#
# NTB_IMPL selects the device:
#   ntbd (default)  vfio-user-pci connected to ntbd at <socket>
#   qemu            the QEMU-internal qntb device (scripts/build-qemu.sh).
#                   <dir>/a.sock and <dir>/b.sock both mean the link socket
#                   <dir>/link.sock; end a listens, end b connects.
#                   QNTB_OPTS adds device properties (e.g. msi-fwd=off).
#                   QNTB_OPTS_<VM> and QNTB_OPTS_END<k>: for one VM's
#                   ends, for its k-th end (see below).
#                   FAST_MW=off uses the message path for windows (default
#                   here: on; the device's own default is off).
#                   FABRIC=<dir>:<port>:<ports> adds one device in fabric
#                   mode (multi-port; scripts/run-fabric.sh) instead;
#                   with ports "two" the device is an end of a two-node link
#                   (<dir>/link.sock, port 0 listens).
#                   ROOT_PORT=1 puts that device (id ntb0) behind a PCIe root
#                   port with native hotplug, so that it can be unplugged.
# QMP_DIR: opens two QMP sockets there, <name>.qmp and <name>.qmp2.
# QEMU_BIN: another QEMU binary (e.g. a build with sanitizers).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NTB_IMPL="${NTB_IMPL:-ntbd}"
if [ -n "${QEMU_BIN:-}" ]; then
    QEMU="$QEMU_BIN"
elif [ "$NTB_IMPL" = qemu ]; then
    QEMU="$ROOT/third_party/install-qntb/bin/qemu-system-x86_64"
else
    QEMU="$ROOT/third_party/install/bin/qemu-system-x86_64"
fi
# KERNEL / INITRD can be overridden (e.g. a KASAN build)
KERNEL="${KERNEL:-$ROOT/third_party/build/linux/arch/x86/boot/bzImage}"
INITRD="${INITRD:-$ROOT/out/initramfs.cpio.gz}"

NAME="${1:?vm name required (a/b)}"; shift
SOCK=""
if [ $# -gt 0 ] && [ "$1" != "--" ]; then SOCK="$1"; shift; fi
[ "${1:-}" = "--" ] && shift

MEM="${MEM:-1G}"
# SMP: vCPUs per guest (more CPUs widen race windows in stress tests)
mkdir -p "$ROOT/out/share"

# Without access to KVM (a container without /dev/kvm, a VM without nested
# virtualization), or with NO_KVM=1, QEMU emulates the CPU: everything
# works, only slower.
ACCEL=(-machine q35,accel=kvm -cpu host)
if [ ! -w /dev/kvm ] || [ -n "${NO_KVM:-}" ]; then
    echo "run-vm.sh: no access to /dev/kvm, using TCG (slow)" >&2
    ACCEL=(-machine q35,accel=tcg -cpu max)
fi
ARGS=(
    "${ACCEL[@]}" -smp "${SMP:-2}"
    # Shared memory so that the vfio-user server can access guest RAM
    -object "memory-backend-memfd,id=ram0,size=$MEM,share=on"
    -machine memory-backend=ram0 -m "$MEM"
    -kernel "$KERNEL" -initrd "$INITRD"
    -append "console=ttyS0 qntb.name=$NAME qntb.impl=$NTB_IMPL loglevel=7${AUTORUN:+ qntb.autorun=$AUTORUN}${SETUP:+ qntb.setup=$SETUP}${KAPPEND:+ $KAPPEND}"
    -nographic -no-reboot
)
# NO_SHARE=1: no 9p share (9p blocks migration by itself)
if [ -z "${NO_SHARE:-}" ]; then
    ARGS+=(-fsdev "local,id=fs0,path=$ROOT/out/share,security_model=none"
           -device virtio-9p-pci,fsdev=fs0,mount_tag=qntbshare)
fi
# NTB ends: SOCK, plus SOCK2 and SOCKS (space-separated) from the environment,
# in this order (the guest sees them at consecutive PCI slots)
# shellcheck disable=SC2086
end=0
for s in "$SOCK" "${SOCK2:-}" ${SOCKS:-}; do
    [ -n "$s" ] || continue
    end=$((end + 1))
    if [ "$NTB_IMPL" = qemu ]; then
        case "$(basename "$s")" in a.sock) srv=on ;; *) srv=off ;; esac
        # QNTB_OPTS_A / QNTB_OPTS_B: device properties for one VM's ends;
        # QNTB_OPTS_END<k>: for this VM's k-th end only (k from 1)
        per="QNTB_OPTS_${NAME^^}"; per="${!per:-}"
        one="QNTB_OPTS_END$end"; one="${!one:-}"
        per="$per${per:+${one:+,}}$one"
        ARGS+=(-device "qntb,socket=$(dirname "$s")/link.sock,server=$srv,fast-mw=${FAST_MW:-on}${QNTB_OPTS:+,$QNTB_OPTS}${per:+,$per}")
    else
        ARGS+=(-device "{\"driver\":\"vfio-user-pci\",\"socket\":{\"path\":\"$s\",\"type\":\"unix\"}}")
    fi
done

if [ -n "${FABRIC:-}" ]; then
    IFS=: read -r fdir fport fports <<< "$FABRIC"
    per="QNTB_OPTS_${NAME^^}"; per="${!per:-}"
    if [ "$fports" = two ]; then
        dev="qntb,socket=$fdir/link.sock,server=$([ "$fport" = 0 ] && echo on || echo off)"
    else
        dev="qntb,fabric=$fdir,port=$fport,ports=$fports"
    fi
    if [ -n "${ROOT_PORT:-}" ]; then
        ARGS+=(-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off
               -device pcie-root-port,id=rp0,chassis=1,slot=1)
        dev="$dev,id=ntb0,bus=rp0"
    fi
    ARGS+=(-device "$dev,fast-mw=${FAST_MW:-on}${QNTB_OPTS:+,$QNTB_OPTS}${per:+,$per}")
fi

# MESH_NET=<group port>: a virtio-net NIC on an L2 network shared by every VM
# started with the same port (UDP multicast on the host's loopback); MAC from
# MESH_MAC. For traffic that should not use the NTB links (control planes).
if [ -n "${MESH_NET:-}" ]; then
    ARGS+=(-netdev "socket,id=mesh,mcast=239.255.42.1:$MESH_NET,localaddr=127.0.0.1"
           -device "virtio-net-pci,netdev=mesh,mac=${MESH_MAC:-52:54:00:42:00:01}")
fi

if [ -n "${QMP_DIR:-}" ]; then
    ARGS+=(-qmp "unix:$QMP_DIR/$NAME.qmp,server=on,wait=off"
           -qmp "unix:$QMP_DIR/$NAME.qmp2,server=on,wait=off")
fi

# the NTB devices as configured, for the log (tests check their options)
for ((i = 0; i + 1 < ${#ARGS[@]}; i++)); do
    [ "${ARGS[$i]}" = -device ] && case "${ARGS[$((i + 1))]}" in
        qntb,*|*vfio-user-pci*) echo "run-vm.sh: -device ${ARGS[$((i + 1))]}" >&2 ;;
    esac
done
exec "$QEMU" "${ARGS[@]}" "$@"
