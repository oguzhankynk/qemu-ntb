#!/bin/bash
# Starts N VMs (a, b, c, ...), each with one qntb device in fabric mode on a
# common N-port fabric (VM a is port 0, b port 1, ...), and runs a guest test
# in all of them. Needs the QEMU-internal device (NTB_IMPL=qemu is implied).
# Usage: scripts/run-fabric.sh <N> <test>        (N = 2..8)
#
# out/share/fabric.txt holds the VM names in port order, on one line.
# TEST_ARGS: one line for the test, in out/share/test-args.
# FAST_MW, QNTB_OPTS and QNTB_OPTS_<VM> work as in run-vm.sh.
# Control network: all VMs share a virtio-net L2 network (MAC
# 52:54:00:42:00:0<port+1>) for traffic that should stay off the NTB device;
# CTRL_NET=0 leaves it out.
#
# Restarting a VM during the test: a guest creates sync/<vm>.kill and the
# harness kills that VM's QEMU (SIGKILL), then creates sync/<vm>.killed. Once
# sync/<vm>.restart exists, the harness starts the VM again (and removes the
# request files). sync/<vm>.boot holds the boot number (1, 2, ...) and is
# written before each start.
# Logs: out/logs/vm-<x>.log (earlier boots: vm-<x>-boot<n>.log), results:
# out/share/result-<x>.txt
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
N="${1:?number of VMs}"; TEST="${2:?test script required}"
case "$N" in [2-8]) ;; *) echo "N must be 2..8" >&2; exit 2 ;; esac
NTB_IMPL=qemu
. "$ROOT/scripts/lib-harness.sh"

VMS=(a b c d e f g h); VMS=("${VMS[@]:0:$N}")
prepare_share
echo "${VMS[*]}" > "$SHARE/fabric.txt"
printf '%s\n' "${TEST_ARGS:-}" > "$SHARE/test-args"
FDIR="$RUN/fabric"
mkdir -p "$FDIR"
NETPORT=""
[ "${CTRL_NET:-1}" != 0 ] && NETPORT=$((20000 + $$ % 20000))

declare -A pid boot port
start_vm() {
    local x=$1
    boot[$x]=$(( ${boot[$x]:-0} + 1 ))
    echo "${boot[$x]}" > "$SHARE/sync/$x.boot"
    FABRIC="$FDIR:${port[$x]}:$N" MESH_NET="$NETPORT" \
        MESH_MAC="52:54:00:42:00:0$((port[$x] + 1))" AUTORUN=autorun.sh \
        timeout "$TIMEOUT" "$ROOT/scripts/run-vm.sh" "$x" \
        > "$LOGS/vm-$x.log" 2>&1 < /dev/null &
    pid[$x]=$!
}

for ((i = 0; i < N; i++)); do
    port[${VMS[$i]}]=$i
    start_vm "${VMS[$i]}"
done

# Serve restart requests until every VM has finished.
declare -A finished=() killed=()
ndone=0 nkilled=0
deadline=$(( $(date +%s) + TIMEOUT * 3 ))
while [ $ndone -lt "$N" ]; do
    for x in "${VMS[@]}"; do
        [ -n "${finished[$x]:-}" ] && continue
        if [ -e "$SHARE/sync/$x.kill" ] && [ -z "${killed[$x]:-}" ]; then
            pkill -KILL -P "${pid[$x]}" -f qemu-system
            wait "${pid[$x]}" 2>/dev/null
            mv "$LOGS/vm-$x.log" "$LOGS/vm-$x-boot${boot[$x]}.log"
            echo "=== $x killed (boot ${boot[$x]})"
            killed[$x]=1; nkilled=$((nkilled + 1))
            touch "$SHARE/sync/$x.killed"
            continue
        fi
        if [ -n "${killed[$x]:-}" ]; then
            if [ -e "$SHARE/sync/$x.restart" ]; then
                rm -f "$SHARE/sync/$x.kill" "$SHARE/sync/$x.restart"
                unset "killed[$x]"; nkilled=$((nkilled - 1))
                start_vm "$x"
                echo "=== $x restarted (boot ${boot[$x]})"
            fi
            continue
        fi
        if ! kill -0 "${pid[$x]}" 2>/dev/null; then
            wait "${pid[$x]}"; check_vm_rc "$x" $?
            finished[$x]=1; ndone=$((ndone + 1))
        fi
    done
    # Nobody left to ask for a restart, or out of time
    [ $((ndone + nkilled)) -ge "$N" ] && break
    [ "$(date +%s)" -gt "$deadline" ] && break
    sleep 0.2
done
for x in "${VMS[@]}"; do
    if [ -n "${killed[$x]:-}" ]; then
        harness_fail "VM $x was killed and never restarted"
    elif [ -z "${finished[$x]:-}" ]; then
        wait "${pid[$x]}"; check_vm_rc "$x" $?
    fi
done
rm -rf "$RUN"

for x in "${VMS[@]}"; do
    check_result "$x"
    for ((b = 1; b < ${boot[$x]}; b++)); do check_kernel_log "$x-boot$b"; done
    check_kernel_log "$x"
done
exit $HARNESS_FAIL
