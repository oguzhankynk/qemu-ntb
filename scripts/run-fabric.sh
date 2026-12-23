#!/bin/bash
# Starts N VMs (a, b, c, ...), each with one qntb device in fabric mode on a
# common N-port fabric (VM a is port 0, b port 1, ...), and runs a guest test
# in all of them. Needs the QEMU-internal device (NTB_IMPL=qemu is implied).
# Usage: scripts/run-fabric.sh <N> <test>        (N = 2..8)
#
# out/share/fabric.txt holds the VM names in port order, on one line.
# TEST_ARGS: one line for the test, in out/share/test-args. out/share/fast-mw
# says whether the devices run with fast-mw (on or off), out/share/qntb-opts
# holds QNTB_OPTS (the options of every VM's device).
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
# sync/<vm>.cycle works as .kill, but before it creates .killed the harness
# starts the VM and kills it again once for every delay in KILL_DELAYS
# (seconds, default below), counted from the moment its device listens on
# the fabric: the device dies while it connects and says HELLO.
# sync/<vm>.replace: the harness starts that VM again while its old QEMU
# still runs, with the fabric directory behind a symlink to an empty
# directory: the new device starts (as slowly as it likes: sanitizer
# builds, many VMs) and listens there, and finds no peer. Then the harness
# stops the old QEMU (SIGSTOP), so that its sockets stay open, moves the new
# device's socket into the fabric directory (the old socket and lock files
# go first; leaving the old lock behind is on purpose) and points the
# symlink at it. The new device's next connect attempt (every 100 ms)
# reaches the lower ports well within their 2 s keepalive: a lower port
# gets a HELLO from a peer whose old connection is still live and replaces
# it. The stopped QEMU is killed REPLACE_KILL_S seconds later. The run
# fails if no lower port logged a replaced connection; the VM must not be
# port 0 (no lower port).
# sync/<vm>.stop: the harness stops that VM's QEMU (SIGSTOP) and creates
# sync/<vm>.paused; sync/<vm>.cont lets it run again (SIGCONT) and creates
# sync/<vm>.resumed. Its connections stay open meanwhile: its peers see a
# peer that has stopped answering.
# With a number in sync/<vm>.stop, SIGSTOP comes that many ms later than
# .paused.
# sync/<vm>.unplug, sync/<vm>.sysreset: scripts/qmp-request.py removes that
# VM's device (device_del; the guest must power the slot off) or resets the
# VM, and checks and times it; its output goes to sync/<vm>.unplugged or
# sync/<vm>.sysreset-done. The file's content: "key=value ..." arguments.
# Needs QMP=1, unplug needs ROOT_PORT=1 too.
# sync/<vm>.count: holds an extended regex; the harness writes the number of
# lines of that VM's log that match it to sync/<vm>.counted.
# TWO_NODE=1 (N = 2): a two-node link instead of a fabric.
# Logs: out/logs/vm-<x>.log (earlier boots: vm-<x>-boot<n>.log), results:
# out/share/result-<x>.txt. A QEMU log with an assertion failure or a
# sanitizer error fails the run. A guest may write out/share/expect-log.txt,
# lines of "<vm> <extended regex>": the run fails unless a log of that VM
# matches each regex; a line given k times needs k matching log lines.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
N="${1:?number of VMs}"; TEST="${2:?test script required}"
case "$N" in [2-8]) ;; *) echo "N must be 2..8" >&2; exit 2 ;; esac
NTB_IMPL=qemu
. "$ROOT/scripts/lib-harness.sh"

# The test modules are copied as they are: refuse a stale one the test uses
for m in "$ROOT"/tests/kmod/*.c; do
    m=${m%.c}
    grep -q "$(basename "$m")" "$TEST" 2>/dev/null || continue
    [ "$m.c" -nt "$m.ko" ] && { echo "$m.ko is missing or older than its source: make -C tests/kmod" >&2; exit 2; }
done
VMS=(a b c d e f g h); VMS=("${VMS[@]:0:$N}")
prepare_share
echo "${VMS[*]}" > "$SHARE/fabric.txt"
printf '%s\n' "${TEST_ARGS:-}" > "$SHARE/test-args"
printf '%s\n' "${FAST_MW:-on}" > "$SHARE/fast-mw"
printf '%s\n' "${QNTB_OPTS:-}" > "$SHARE/qntb-opts"
FDIR="$RUN/fabric"
mkdir -p "$FDIR"
KILL_DELAYS="${KILL_DELAYS:-0 0 0.001 0.002 0.005 0.01 0.02 0.05 0.1 0.2 0.3 0.5}"
REPLACE_KILL_S="${REPLACE_KILL_S:-5}"
[ -n "${QMP:-}" ] && export QMP_DIR="$RUN"
PORTS=$N
if [ -n "${TWO_NODE:-}" ]; then
    [ "$N" = 2 ] || { echo "TWO_NODE needs N = 2" >&2; exit 2; }
    PORTS=two
fi
printf '%s\n' "${TWO_NODE:+two-node}" > "$SHARE/link-mode"
NETPORT=""
[ "${CTRL_NET:-1}" != 0 ] && NETPORT=$((20000 + $$ % 20000))

declare -A pid boot port
# start_vm <vm> [fabric dir]
start_vm() {
    local x=$1
    boot[$x]=$(( ${boot[$x]:-0} + 1 ))
    echo "${boot[$x]}" > "$SHARE/sync/$x.boot"
    FABRIC="${2:-$FDIR}:${port[$x]}:$PORTS" MESH_NET="$NETPORT" \
        MESH_MAC="52:54:00:42:00:0$((port[$x] + 1))" AUTORUN=autorun.sh \
        timeout "$TIMEOUT" "$ROOT/scripts/run-vm.sh" "$x" \
        > "$LOGS/vm-$x.log" 2>&1 < /dev/null &
    pid[$x]=$!
}

# Kills VM $1's QEMU and keeps its log as the log of that boot.
kill_vm() {
    local x=$1
    pkill -KILL -P "${pid[$x]}"     # QEMU is timeout's only child
    wait "${pid[$x]}" 2>/dev/null
    mv "$LOGS/vm-$x.log" "$LOGS/vm-$x-boot${boot[$x]}.log"
}

# Waits up to 60 s for the fabric socket of VM $1's device [in dir $2].
wait_sock() {
    local t=0 sock="${2:-$FDIR}/port${port[$1]}.sock"
    while [ ! -S "$sock" ]; do
        [ $((t += 1)) -gt 6000 ] && return 1
        sleep 0.01
    done
}

# Starts VM $1 and kills it again for every delay in KILL_DELAYS. No other
# request is served meanwhile.
kill_cycles() {
    local x=$1 d
    for d in $KILL_DELAYS; do
        rm -f "$FDIR/port${port[$x]}.sock"  # wait for the new device's socket
        start_vm "$x"
        if ! wait_sock "$x"; then
            harness_fail "VM $x: its device did not listen within 60 s (cycle ${d}s)"
            kill_vm "$x"
            return
        fi
        sleep "$d"
        kill_vm "$x"
        echo "=== $x killed ${d}s after its device listened (boot ${boot[$x]})"
    done
}

for ((i = 0; i < N; i++)); do
    port[${VMS[$i]}]=$i
    start_vm "${VMS[$i]}"
done

# Serve restart requests until every VM has finished.
declare -A finished=() killed=() stopped=() stopped_pid=() stop_due=() paused=()
ndone=0 nkilled=0 replaced=""
deadline=$(( $(date +%s) + TIMEOUT * 3 ))
while [ $ndone -lt "$N" ]; do
    for x in "${VMS[@]}"; do
        if [ -n "${stopped[$x]:-}" ] && [ "$(date +%s)" -ge "${stop_due[$x]}" ]; then
            kill -KILL "${stopped[$x]}"
            wait "${stopped_pid[$x]}" 2>/dev/null
            echo "=== $x: stopped QEMU of the earlier boot killed"
            unset "stopped[$x]"
        fi
        if [ -n "${finished[$x]:-}" ]; then
            for r in kill cycle replace; do
                [ -e "$SHARE/sync/$x.$r" ] || continue
                harness_fail "VM $x had finished when sync/$x.$r came"
                rm -f "$SHARE/sync/$x.$r"
            done
            continue
        fi
        if [ -e "$SHARE/sync/$x.stop" ] && [ -z "${paused[$x]:-}" ]; then
            stop_ms=$(cat "$SHARE/sync/$x.stop"); rm -f "$SHARE/sync/$x.stop"
            paused[$x]=$(pgrep -P "${pid[$x]}")
            if [ -z "${paused[$x]}" ]; then
                harness_fail "VM $x: no QEMU to stop"
                unset "paused[$x]"
            else
                if [ "${stop_ms:-0}" -gt 0 ]; then
                    (sleep "$(printf '%d.%03d' $((stop_ms / 1000)) $((stop_ms % 1000)))"
                     kill -STOP "${paused[$x]}") &
                else
                    kill -STOP "${paused[$x]}"
                fi
                echo "=== $x stopped (SIGSTOP, ${stop_ms:-0} ms later)"
                touch "$SHARE/sync/$x.paused"
            fi
            continue
        fi
        if [ -e "$SHARE/sync/$x.cont" ] && [ -n "${paused[$x]:-}" ]; then
            rm -f "$SHARE/sync/$x.cont"
            kill -CONT "${paused[$x]}"
            unset "paused[$x]"
            echo "=== $x continued (SIGCONT)"
            touch "$SHARE/sync/$x.resumed"
            continue
        fi
        for r in unplug sysreset; do
            [ -e "$SHARE/sync/$x.$r" ] || continue
            args=$(cat "$SHARE/sync/$x.$r"); rm -f "$SHARE/sync/$x.$r"
            echo "=== $x: $r $args"
            # shellcheck disable=SC2086
            python3 "$ROOT/scripts/qmp-request.py" "$r" "$x" "$RUN" "$SHARE/sync" \
                "$(pgrep -P "${pid[$x]}")" $args > "$LOGS/qmp-$x.txt" 2>&1 < /dev/null &
        done
        if [ -s "$SHARE/sync/$x.count" ]; then
            grep -caE -f "$SHARE/sync/$x.count" "$LOGS/vm-$x.log" > "$SHARE/sync/$x.counting"
            rm -f "$SHARE/sync/$x.count"
            mv "$SHARE/sync/$x.counting" "$SHARE/sync/$x.counted"
        fi
        if [ -e "$SHARE/sync/$x.replace" ] && [ -z "${killed[$x]:-}" ]; then
            rm -f "$SHARE/sync/$x.replace"
            if [ "${port[$x]}" = 0 ]; then
                harness_fail "replace: VM $x is port 0, no lower port can replace its connection"
                continue
            fi
            old=$(pgrep -P "${pid[$x]}")
            if [ -z "$old" ]; then
                harness_fail "replace: VM $x has no QEMU"
                continue
            fi
            # a directory and link per boot: the running QEMU of an earlier
            # replace still holds its lock through the previous link
            ob=${boot[$x]} opid=${pid[$x]}
            wdir="$RUN/fabric-wait-$x-$((ob + 1))" alt="$RUN/fabric-$x-$((ob + 1))"
            mkdir -p "$wdir"; ln -sfn "$wdir" "$alt"
            mv "$LOGS/vm-$x.log" "$LOGS/vm-$x-boot$ob.log"
            start_vm "$x" "$alt"
            if ! wait_sock "$x" "$wdir"; then
                # the new QEMU goes; the old one keeps running as it was
                harness_fail "replace: the new device of VM $x did not listen within 60 s"
                kill_vm "$x"
                mv "$LOGS/vm-$x-boot$ob.log" "$LOGS/vm-$x.log"
                boot[$x]=$ob pid[$x]=$opid
                echo "$ob" > "$SHARE/sync/$x.boot"
                continue
            fi
            stopped[$x]=$old
            stopped_pid[$x]=$opid
            kill -STOP "$old"
            rm -f "$FDIR/port${port[$x]}.sock" "$FDIR/port${port[$x]}.lock"
            mv "$wdir/port${port[$x]}.sock" "$FDIR/"
            ln -s "$FDIR" "$alt.new" && mv -T "$alt.new" "$alt"
            stop_due[$x]=$(( $(date +%s) + REPLACE_KILL_S ))
            replaced="$replaced $x"
            echo "=== $x started again, old QEMU stopped (boot ${boot[$x]})"
            continue
        fi
        if [ -z "${killed[$x]:-}" ] &&
           { [ -e "$SHARE/sync/$x.kill" ] || [ -e "$SHARE/sync/$x.cycle" ]; }; then
            kill_vm "$x"
            echo "=== $x killed (boot ${boot[$x]})"
            [ -e "$SHARE/sync/$x.cycle" ] && kill_cycles "$x"
            killed[$x]=1; nkilled=$((nkilled + 1))
            touch "$SHARE/sync/$x.killed"
            continue
        fi
        if [ -n "${killed[$x]:-}" ]; then
            if [ -e "$SHARE/sync/$x.restart" ]; then
                rm -f "$SHARE/sync/$x.kill" "$SHARE/sync/$x.cycle" \
                      "$SHARE/sync/$x.killed" "$SHARE/sync/$x.restart"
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
for x in "${!stopped[@]}"; do
    kill -KILL "${stopped[$x]}"; wait "${stopped_pid[$x]}" 2>/dev/null
done
for x in "${!paused[@]}"; do
    harness_fail "VM $x was stopped and never continued"
    kill -CONT "${paused[$x]}"
done
for x in "${VMS[@]}"; do
    if [ -n "${killed[$x]:-}" ]; then
        harness_fail "VM $x was killed and never restarted"
    elif [ -n "${paused[$x]:-}" ]; then
        wait "${pid[$x]}"     # failed above; its exit code says no more
    elif [ -z "${finished[$x]:-}" ]; then
        wait "${pid[$x]}"; check_vm_rc "$x" $?
    fi
done
rm -rf "$RUN"

# The replace path: a lower port saw the new connection replace the old one
for x in $replaced; do
    [ "${port[$x]}" = 0 ] && continue
    grep -q "port ${port[$x]} connected, replacing" "$LOGS"/vm-*.log ||
        harness_fail "no peer replaced the old connection of VM $x"
done
QPAT='Assertion .*failed|ERROR: AddressSanitizer|ERROR: LeakSanitizer|runtime error:'
for f in "$LOGS"/vm-*.log; do
    if grep -qE "$QPAT" "$f"; then
        harness_fail "$(basename "$f"): QEMU assertion or sanitizer error"
        grep -E "$QPAT" "$f" | head -n 5
    fi
done

if [ -f "$SHARE/expect-log.txt" ]; then
    while read -r k x re; do
        [ -n "$x" ] || continue
        n=$(cat "$LOGS/vm-$x".log "$LOGS/vm-$x"-boot*.log 2>/dev/null | grep -caE "$re")
        [ "$n" -ge "$k" ] ||
            harness_fail "VM $x: $n QEMU log lines match '$re', want $k"
    done < <(sort "$SHARE/expect-log.txt" | uniq -c)
fi

for x in "${VMS[@]}"; do
    check_result "$x"
    for ((b = 1; b < ${boot[$x]}; b++)); do check_kernel_log "$x-boot$b"; done
    check_kernel_log "$x"
done
exit $HARNESS_FAIL
