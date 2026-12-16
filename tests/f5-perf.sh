#!/bin/sh
# ntb_perf on a fabric (runs under scripts/run-fabric.sh). This records
# what the stock client does; it does not decide whether it is right.
# Every port loads ntb_perf (message mode with message registers, the
# default; scratchpad mode with QNTB_OPTS=msg=off). Each port saves its
# info file, then the ports take turns: each runs a test to every peer
# (CPU copies, 1 MiB in 64 KiB chunks; a test waits at most 20 s for the
# peer's setup) and saves the result. A module given
# with EXTRA_SHARE as ntb_perf-fix.ko is loaded instead of the stock one.
# Results: out/share/perf-<vm>.txt; ntb_perf's kernel log lines are in the
# VM logs. Checks: the modules load and unload, the info file names every
# peer, and no kernel BUG, Oops, KASAN report or WARNING appears.
ME="$1"
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
OUT=$SHARE/perf-$ME.txt
FAILS=0
: > "$RES"; : > "$OUT"
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }
wait_file() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ $i -gt $(($2 * 10)) ] && return 1; sleep 0.1; done; }
barrier() {
    touch "$SYNC/$ME.$1"
    for v in $ALL; do wait_file "$SYNC/$v.$1" 300 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); done
NP=$((N - 1))
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
MSG=on; grep -q 'msg=off' $SHARE/qntb-opts 2>/dev/null && MSG=off
FIX=no; [ -e $SHARE/ntb_perf-fix.ko ] && FIX=yes
log "fabric: $ME port $P of $N, msg $MSG, ntb_perf-fix $FIX"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko || fail "ntb_hw_qntb"
barrier loaded
if [ $FIX = yes ]; then
    insmod $SHARE/ntb_perf-fix.ko chunk_order=16 total_order=20 || fail "insmod ntb_perf-fix"
else
    modprobe ntb_perf chunk_order=16 total_order=20 || fail "modprobe ntb_perf"
fi
D=$(ls -d /sys/kernel/debug/ntb_perf/* 2>/dev/null | head -n 1)
[ -n "$D" ] && pass "ntb_perf bound" || fail "ntb_perf did not bind: $(dmesg | grep -i perf | tail -n 2)"
barrier started
sleep 5                         # links up, commands exchanged
{ echo "=== info, $ME port $P"; cat $D/info; } >> $OUT
n=$(grep -c "^Port [0-9]* (" $D/info)
[ "$n" = $NP ] && pass "info lists $n peers" || fail "info lists $n peers, want $NP"
grep -o "Out buff phys addr .*" $D/info | sort | uniq -c | sed 's/^ */INFO outbuf: /' |
    while read -r l; do log "$l"; done
barrier info

S=0; while [ $S -lt $N ]; do
    if [ $P = $S ]; then
        i=0; while [ $i -lt $NP ]; do
            q=$(port_of $i); ok=0
            # a write to run waits until that peer's setup is done
            timeout 20 sh -c "echo $i > $D/run" 2>/dev/null && ok=1
            { echo "=== run to peer $i (port $q), ok $ok"; timeout 10 cat $D/run; } >> $OUT 2>&1
            if [ $ok = 1 ]; then
                log "INFO port $P -> port $q: $(timeout 10 cat $D/run | grep -E 'copied|error' | head -n 1 | sed 's/^ *//')"
            else
                log "INFO port $P -> port $q: the test did not start within 20 s (the peer's setup is not done)"
            fi
            i=$((i + 1))
        done
    fi
    barrier ran$S
    S=$((S + 1))
done

dmesg | grep -i "perf" | grep -iE "err|fail|fault|too big|couldn" | sed 's/^/INFO dmesg: /' |
    head -n 20 | while read -r l; do log "$l"; done
barrier done
rmmod ntb_perf && pass "ntb_perf removed" || fail "rmmod ntb_perf"
barrier unloaded
rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod ntb_hw_qntb"
dmesg | grep -E "BUG:|Oops|KASAN|WARNING:" > /tmp/bad
[ -s /tmp/bad ] && fail "kernel report: $(head -n 2 /tmp/bad | tr "\n" " ")" || pass "no kernel bug, oops, KASAN report or warning"
log "RESULT: $FAILS failures"
