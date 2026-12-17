#!/bin/sh
# The call deadline (call-timeout-ms) of the QEMU device in fabric mode:
# a peer that keeps sending keepalives but never answers a call holds a
# vCPU only until the deadline, once (runs under scripts/run-fabric.sh,
# N >= 3).
#
# The last VM (MUTED) runs with the test-only property x-mute-calls set to
# sync/<vm>.mute in the share; while that file exists, its device leaves
# SYNC, SPAD_RD, MW_RD, acked MW_WR and MSG_WR requests unanswered. The first VM
# (CALLER) then, one round each:
# - sync: writes a peer scratchpad of MUTED (posted) and reads one of its
#   own scratchpads, which needs a barrier SYNC with MUTED;
# - spad: reads a peer scratchpad of MUTED (SPAD_RD);
# - dma (fast-mw off only; with fast-mw the copy takes the mapping and
#   makes no call): a dmaengine copy into MUTED's window waits for its
#   MW_WR, and the CALLER clears BME meanwhile, which waits for that chunk
#   with the BQL held.
# Each wait must end at the deadline (TEST_ARGS: the CALLER's
# call-timeout-ms, default 2500), not earlier and not much later: the
# connection to MUTED stays alive through its keepalives, so only the
# deadline ends the wait (timed from a kernel log marker to the driver's
# link down message). With a deadline above the 2 s silence timeout this
# shows that keepalives alone would have kept the vCPU waiting. The SYNC
# read returns the local value, the SPAD_RD read all ones, and the link to
# MUTED goes down; the CALLER's QEMU logs which request missed the deadline
# (checked by the harness, expect-log.txt).
#
# MUTED stays muted afterwards: two more reads must not wait. MUTED
# connects again at once, but the CALLER takes it back only after a damping
# wait (1 s after the first miss; an answer in time between the rounds
# starts it over), and the new session needs no SYNC, even with fast-mw,
# where each side has an inbound window open for the other and sends a
# GRANT as soon as the session is present: the link comes back while MUTED
# is still muted, and a read after that does not wait either. The other
# VMs read the CALLER's scratchpads meanwhile, without delay, and their
# links to MUTED stay up.
#
# Run: QNTB_OPTS_<MUTED>=x-mute-calls=<abs path of out/share>/sync/<muted>.mute
#      [QNTB_OPTS_A=call-timeout-ms=<ms> TEST_ARGS=<ms>]
#      scripts/run-fabric.sh <N> tests/f8-deadline.sh
ME="$1"
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
FAILS=0
: > "$RES"
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }
wait_file() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ $i -gt $(($2 * 10)) ] && return 1; sleep 0.1; done; }
barrier() {
    touch "$SYNC/$ME.$1"
    for v in $ALL; do wait_file "$SYNC/$v.$1" 120 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}
hex() { printf '%#x' "$1"; }
now_ms() { bash -c 'echo $(( ${EPOCHREALTIME/./} / 1000 ))'; }

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); MUTED=$v; done
CALLER=$(echo $ALL | cut -d' ' -f1)
NP=$((N - 1)); MP=$NP
pidx_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 - 1)); fi; }
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
me_at() { if [ "$P" -lt "$1" ]; then echo "$P"; else echo $((P - 1)); fi; }   # our pidx at port $1
DL=$(cat $SHARE/test-args); DL=${DL:-2500}
# tolerances, which must stay below one deadline more or less (see cut_ms);
# at 1000 ms that is 250 and 500 ms, too little for slow (sanitizer) builds
EARLY=$((DL / 4)); [ $EARLY -gt 500 ] && EARLY=500
LATE=$((DL / 2)); [ $LATE -gt 1000 ] && LATE=1000
FAST=$(cat $SHARE/fast-mw 2>/dev/null)
log "fabric: $ME port $P of $N, caller $CALLER, muted $MUTED, deadline $DL ms, fast-mw $FAST"
[ $N -ge 3 ] || { fail "needs N >= 3 (a bystander)"; log "RESULT: $FAILS failures"; exit 0; }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
echo $((0x5d000000 + P)) > $D/spad0
echo Y > $D/link
up_all() {
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "$1: peer$i link not up"
        i=$((i + 1))
    done
}
up_all "start"

MI=$(pidx_of $MP)          # MUTED's pidx here (not used by MUTED itself)
CI=$(pidx_of 0)            # CALLER's pidx here
# The CALLER and MUTED open their low slot for each other (64 KiB): MUTED's
# is the CALLER's DMA target, and with fast-mw each side grants its slot to
# the other at the start of every session.
if [ "$ME" = "$CALLER" ]; then
    echo 65536 > $D/peer$MI/mw_trans$(me_at $MP) || fail "mw_trans for $MUTED"
elif [ "$ME" = "$MUTED" ]; then
    echo 65536 > $D/peer$CI/mw_trans$(me_at 0) || fail "mw_trans for $CALLER"
fi
barrier up

ROUNDS="sync spad"
[ "$FAST" = on ] || ROUNDS="$ROUNDS dma"

# <name>: one muted round; CALLER runs read_<name>, MUTED mutes, the others
# watch.
round() {
    if [ "$ME" = "$MUTED" ]; then
        touch $SYNC/$ME.mute
        touch $SYNC/muted-$1
        wait_file $SYNC/measured-$1 120 || fail "$1: no measurement"
        rm -f $SYNC/$ME.mute
        touch $SYNC/unmuted-$1
    elif [ "$ME" = "$CALLER" ]; then
        wait_file $SYNC/muted-$1 60 || fail "$1: $MUTED did not mute"
        sleep 0.3
        read_$1
        still_muted $1
        touch $SYNC/measured-$1
        wait_file $SYNC/unmuted-$1 60
        # an answer in time: the damping starts over for the next round
        timeout 30 sh -c "echo Y > $D/peer$MI/link_event"
        t0=$(now_ms); r=$(($(cat $D/peer$MI/spad0))); t1=$(now_ms)
        [ "$r" = $((0x5d000000 + MP)) ] && [ $((t1 - t0)) -lt 500 ] &&
            pass "$1: $MUTED answers again, spad0 $(hex $r) in $((t1 - t0)) ms" ||
            fail "$1: $MUTED after unmute: spad0 $(hex $r) in $((t1 - t0)) ms"
    else
        # the CALLER's device answers us while its vCPU waits
        wait_file $SYNC/muted-$1 60 || fail "$1: $MUTED did not mute"
        worst=0; n=0; end=$(( $(now_ms) + DL + 1500 ))
        while [ "$(now_ms)" -lt $end ]; do
            t0=$(now_ms); r=$(($(cat $D/peer$CI/spad0))); t1=$(now_ms)
            [ "$r" = $((0x5d000000)) ] || fail "$1: CALLER spad0 read $(hex $r)"
            [ $((t1 - t0)) -gt $worst ] && worst=$((t1 - t0))
            n=$((n + 1))
        done
        [ $worst -lt 500 ] && pass "$1: $n reads of $CALLER's scratchpad meanwhile, worst $worst ms" ||
            fail "$1: a read of $CALLER's scratchpad took $worst ms"
        [ "$(cat $D/peer$MI/link)" = Y ] && pass "$1: our link to $MUTED stayed up" ||
            fail "$1: our link to $MUTED went down"
        wait_file $SYNC/unmuted-$1 60
    fi
    up_all "after $1"
    barrier settled-$1
}

# The wait ends when the device drops the connection; the driver logs the
# link going down a few ms later. Time it from a marker in the kernel log;
# the read itself also includes the shell's own work around it. The guest
# clock may lose a little time while a vCPU holds the BQL for that long
# (the clocksource watchdog can switch it to a clock read through QEMU), so
# the lower bounds allow EARLY ms (500 at most); the upper bounds allow LATE
# ms (1000 at most), too little for a second deadline.
mark() { echo "f8-deadline: $1" > /dev/kmsg; }
cut_ms() {          # <marker>: ms from the marker to MUTED's link down
    dmesg | awk -v m="f8-deadline: $1" -v d="peer $MI (port $MP): link down" '
        function t(l) { sub(/^\[ */, "", l); sub(/\].*/, "", l); return l * 1000 }
        index($0, m) { s = t($0); next }
        s != "" && index($0, d) { printf "%d\n", t($0) - s; exit }'
}
back_ms() {         # <marker>: ms from MUTED's link down to its link up
    dmesg | awk -v m="f8-deadline: $1" -v d="peer $MI (port $MP): link down" \
                -v u="peer $MI (port $MP): link up" '
        function t(l) { sub(/^\[ */, "", l); sub(/\].*/, "", l); return l * 1000 }
        index($0, m) { s = 1; next }
        s && !dn && index($0, d) { dn = t($0); next }
        dn && index($0, u) { printf "%d\n", t($0) - dn; exit }'
}
check_cut() {       # <what> <marker>
    c=$(cut_ms $2); lo=$((DL - EARLY)); hi=$((DL + LATE))
    if [ -n "$c" ] && [ $c -ge $lo ] && [ $c -le $hi ]; then
        pass "$1: the wait ended at the deadline, $c ms (deadline $DL)"
    else
        fail "$1: the link went down after '$c' ms, want $lo..$hi"
    fi
    [ -n "$c" ] && [ $DL -gt 2500 ] && [ $c -gt 2500 ] &&
        pass "$1: the wait outlived the 2 s silence timeout: keepalives kept it alive"
}
check_read() {      # <what> <ms the read took>
    [ $2 -ge $((DL - EARLY)) ] && [ $2 -le $((DL + LATE)) ] &&
        pass "$1: the read took $2 ms, one deadline" || fail "$1: the read took $2 ms"
}
quick_read() {      # <what>: a local scratchpad read that must not wait
    t0=$(now_ms); r=$(($(cat $D/spad0))); t1=$(now_ms)
    [ "$r" = $((0x5d000000)) ] && [ $((t1 - t0)) -lt 500 ] &&
        pass "$1: a read in $((t1 - t0)) ms" || fail "$1: read $(hex $r) in $((t1 - t0)) ms"
}

# MUTED is still muted: no read waits for it again, and its link comes
# back after the damping wait
still_muted() {
    quick_read "$1: still muted, second read"
    quick_read "$1: still muted, third read"
    timeout 40 sh -c "echo Y > $D/peer$MI/link_event" &&
        pass "$1: the link to $MUTED came back while it was muted" ||
        fail "$1: the link to $MUTED did not come back while it was muted"
    if [ $1 != dma ]; then      # BME = 0 may have eaten the link interrupts
        b=$(back_ms $1)
        [ -n "$b" ] && [ $b -ge 900 ] && [ $b -le 2500 ] &&
            pass "$1: it was taken back after $b ms (damping 1 s)" ||
            fail "$1: it was taken back after '$b' ms, want 900..2500 (damping 1 s)"
    fi
    quick_read "$1: still muted, a read in the new session"
}

# With fast-mw the CALLER has MUTED's window mapped, so the posted write
# is made non-posted to stay in order with direct stores (SPEC 13.1): the
# SYNC, and so the wait, comes with the write already. Time both.
read_sync() {
    mark sync
    t0=$(now_ms)
    echo $((0x7e57)) > $D/peer$MI/spad1 || fail "sync: peer spad write"
    r=$(($(cat $D/spad0))); t1=$(now_ms)
    [ "$r" = $((0x5d000000)) ] && pass "sync: the read returned the local value" ||
        fail "sync: the read returned $(hex $r)"
    sleep 0.5
    check_cut "sync: a barrier read after a posted write" sync
    check_read "sync" $((t1 - t0))
}

read_spad() {
    mark spad
    t0=$(now_ms); r=$(cat $D/peer$MI/spad0); t1=$(now_ms)
    [ "$r" = 0xffffffff ] && pass "spad: the read returned all ones" ||
        fail "spad: the read returned $r"
    sleep 0.5
    check_cut "spad: a peer scratchpad read" spad
    check_read "spad" $((t1 - t0))
}

# config space COMMAND (offset 4), one byte at a time
cmd_get() { od -An -tu2 -j4 -N2 $DEV/config | tr -d ' '; }
cmd_set() {
    printf "\\$(printf %o $(($1 & 0xff)))\\$(printf %o $(($1 >> 8)))" |
        dd of=$DEV/config bs=1 seek=4 count=2 conv=notrunc 2>/dev/null
}
read_dma() {
    c=1; while [ $c -lt $NP ]; do c=$((c * 2)); done
    l=$(sed -n 3p $DEV/resource)
    ws=$(( ($(echo $l | cut -d' ' -f2) - $(echo $l | cut -d' ' -f1) + 1) / c ))
    mark dma
    # the copy waits for its MW_WR; its result does not matter here
    (insmod $SHARE/qntb_dmaclient.ko dev=$(basename $DEV) step=good bar=2 \
        off=$((MI * ws + 4096)) pattern=$((0x5c)); rmmod qntb_dmaclient) \
        > /dev/null 2>&1 &
    sleep 0.5
    cmd=$(cmd_get)
    t0=$(now_ms); cmd_set $((cmd & ~4)); t1=$(now_ms)
    cmd_set $cmd
    # the chunk began 0.5 s before
    [ $((t1 - t0)) -ge $((DL - 500 - EARLY)) ] && [ $((t1 - t0)) -le $((DL - 500 + LATE)) ] &&
        pass "dma: BME = 0 waited $((t1 - t0)) ms for the chunk in flight, up to its deadline" ||
        fail "dma: BME = 0 took $((t1 - t0)) ms (deadline $DL, the chunk began 0.5 s before)"
    wait
    [ "$(cmd_get)" = "$cmd" ] && pass "dma: COMMAND restored" || fail "dma: COMMAND $(cmd_get), want $cmd"
}

# a working baseline first
if [ "$ME" = "$CALLER" ]; then
    t0=$(now_ms); r=$(($(cat $D/peer$MI/spad0))); t1=$(now_ms)
    [ "$r" = $((0x5d000000 + MP)) ] && [ $((t1 - t0)) -lt 500 ] &&
        pass "baseline: $MUTED's spad0 $(hex $r) in $((t1 - t0)) ms" ||
        fail "baseline: $MUTED's spad0 $(hex $r) in $((t1 - t0)) ms"
    : > $SHARE/expect-log.txt
    for t in SYNC SPAD_RD $([ "$FAST" = on ] || echo MW_WR); do
        echo "$CALLER peer port $MP did not answer $t within call-timeout-ms \\($DL ms\\)" \
            >> $SHARE/expect-log.txt
    done
fi
barrier base

for rd in $ROUNDS; do round $rd; done

barrier done
# close the slots first: ntb_tool's remove frees open ones after their
# debugfs files are gone (the known tool_clear_mws use-after-free)
if [ "$ME" = "$CALLER" ]; then
    echo 0 > $D/peer$MI/mw_trans$(me_at $MP)
elif [ "$ME" = "$MUTED" ]; then
    echo 0 > $D/peer$CI/mw_trans$(me_at 0)
fi
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
