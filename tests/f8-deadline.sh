#!/bin/sh
# The call deadline (call-timeout-ms) of the QEMU device in fabric mode:
# a peer that keeps sending keepalives but never answers a barrier SYNC or
# a peer scratchpad read holds a vCPU only until the deadline (runs under
# scripts/run-fabric.sh, N >= 3).
#
# The last VM (MUTED) runs with the test-only property x-mute-calls set to
# sync/<vm>.mute in the share; while that file exists, its device leaves
# SYNC and SPAD_RD requests unanswered. The first VM (CALLER) then:
# - SYNC: writes a peer scratchpad of MUTED (posted) and reads one of its
#   own scratchpads, which needs a barrier SYNC with MUTED;
# - SPAD_RD: reads a peer scratchpad of MUTED.
# Each wait must end at the deadline (TEST_ARGS: the CALLER's
# call-timeout-ms, default 2500), not earlier and not much later: the
# connection to MUTED stays alive through its keepalives, so only the
# deadline ends the wait (timed from a kernel log marker to the driver's
# link down message). With a deadline above the 2 s silence timeout this
# shows that keepalives alone would have kept the vCPU waiting. The SYNC
# read returns the local value, the SPAD_RD read all ones, and the link to
# MUTED goes down; the CALLER's QEMU logs the deadline (checked by the
# harness, expect-log.txt). The other VMs read the CALLER's scratchpads
# meanwhile, without delay, and their links to MUTED stay up.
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
DL=$(cat $SHARE/test-args); DL=${DL:-2500}
log "fabric: $ME port $P of $N, caller $CALLER, muted $MUTED, deadline $DL ms"
[ $N -ge 3 ] || { fail "needs N >= 3 (a bystander)"; log "RESULT: $FAILS failures"; exit 0; }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
echo $((0x5d000000 + P)) > $D/spad0
echo Y > $D/link
up_all() {
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "$1: peer$i link not up"
        i=$((i + 1))
    done
}
up_all "start"
barrier up

MI=$(pidx_of $MP)          # MUTED's pidx here (not used by MUTED itself)
CI=$(pidx_of 0)            # CALLER's pidx here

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
        touch $SYNC/measured-$1
        timeout 30 sh -c "echo N > $D/peer$MI/link_event" &&
            pass "$1: the link to $MUTED went down" ||
            fail "$1: the link to $MUTED stayed up"
        wait_file $SYNC/unmuted-$1 60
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
    # MUTED answers again: every link comes back and stays (a link that was
    # cut by a wait that began while muted may drop once more meanwhile)
    sleep $((DL / 1000 + 3))
    up_all "after $1"
    barrier settled-$1
}

# The wait ends when the device drops the connection; the driver logs the
# link going down a few ms later. Time it from a marker in the kernel log:
# the read itself may take longer, because the link comes back while MUTED
# is still muted, and the next BAR0 read (the driver's interrupt handler,
# say) waits for its SYNC as well, holding the BQL that every vCPU needs.
mark() { echo "f8-deadline: $1" > /dev/kmsg; }
cut_ms() {          # <marker>: ms from the marker to MUTED's link down
    dmesg | awk -v m="f8-deadline: $1" -v d="peer $MI (port $MP): link down" '
        function t(l) { sub(/^\[ */, "", l); sub(/\].*/, "", l); return l * 1000 }
        index($0, m) { s = t($0); next }
        s != "" && index($0, d) { printf "%d\n", t($0) - s; exit }'
}
# MUTED's device connects again within milliseconds of the drop, and the
# new session's handshake counts for the barrier: if a BAR0 read (the rest
# of this one's read(), the interrupt handler) comes before the main loop
# has raised the link-down interrupt, it waits a second deadline first.
check_time() {      # <what> <marker> <ms the read took>
    c=$(cut_ms $2); lo=$((DL - 50)); hi=$((DL + 1000))
    if [ -n "$c" ] && [ $c -ge $lo ] && [ $c -le $hi ]; then
        pass "$1: the wait ended at the deadline, $c ms (deadline $DL)"
    elif [ -n "$c" ] && [ $c -ge $((lo + DL)) ] && [ $c -le $((hi + DL)) ]; then
        pass "$1: two waits ended at the deadline each, $c ms (deadline $DL; the peer was back before the link-down interrupt)"
    else
        fail "$1: the link went down after '$c' ms, want $lo..$hi (or twice the deadline)"
    fi
    [ -n "$c" ] && [ $DL -gt 2500 ] && [ $c -gt 2500 ] &&
        pass "$1: the wait outlived the 2 s silence timeout: keepalives kept it alive"
    [ $3 -ge $lo ] && [ $3 -le $((2 * DL + 1500)) ] &&
        pass "$1: the read took $3 ms" || fail "$1: the read took $3 ms"
}

read_sync() {
    echo $((0x7e57)) > $D/peer$MI/spad1 || fail "sync: peer spad write"
    mark sync
    t0=$(now_ms); r=$(($(cat $D/spad0))); t1=$(now_ms)
    [ "$r" = $((0x5d000000)) ] && pass "sync: the read returned the local value" ||
        fail "sync: the read returned $(hex $r)"
    sleep 0.5
    check_time "sync: a barrier read after a posted write" sync $((t1 - t0))
}

read_spad() {
    mark spad
    t0=$(now_ms); r=$(cat $D/peer$MI/spad0); t1=$(now_ms)
    [ "$r" = 0xffffffff ] && pass "spad: the read returned all ones" ||
        fail "spad: the read returned $r"
    sleep 0.5
    check_time "spad: a peer scratchpad read" spad $((t1 - t0))
}

# a working baseline first
if [ "$ME" = "$CALLER" ]; then
    t0=$(now_ms); r=$(($(cat $D/peer$MI/spad0))); t1=$(now_ms)
    [ "$r" = $((0x5d000000 + MP)) ] && [ $((t1 - t0)) -lt 500 ] &&
        pass "baseline: $MUTED's spad0 $(hex $r) in $((t1 - t0)) ms" ||
        fail "baseline: $MUTED's spad0 $(hex $r) in $((t1 - t0)) ms"
    echo "$CALLER peer did not answer within call-timeout-ms \\($DL ms\\)" \
        > $SHARE/expect-log.txt
fi
barrier base

round sync
round spad

if [ "$ME" = "$CALLER" ]; then
    t0=$(now_ms); r=$(($(cat $D/peer$MI/spad0))); t1=$(now_ms)
    [ "$r" = $((0x5d000000 + MP)) ] && [ $((t1 - t0)) -lt 500 ] &&
        pass "after: $MUTED answers again, spad0 $(hex $r) in $((t1 - t0)) ms" ||
        fail "after: $MUTED's spad0 $(hex $r) in $((t1 - t0)) ms"
fi
barrier done
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
