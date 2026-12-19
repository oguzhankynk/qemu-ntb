#!/bin/sh
# The bound on the wait for DMA chunks in flight (runs under
# scripts/run-fabric.sh, N >= 3; needs tests/kmod built). Clearing BME waits,
# with the BQL held, until no chunk moves. Normally the chunk's own call ends
# at its deadline, before that wait gives up. Here the first VM (CALLER) runs
# with the test-only property x-dma-no-deadline, so only the bound of the wait
# itself ends it, and all the others run with x-mute-calls and answer no call
# while muted, but send keepalives. Rounds:
# - one: only channel 3 has a chunk in flight, to the last peer;
# - all: every channel has one, spread over all peers, at least one peer with
#   two channels.
# After 3.5 s the chunks must still be in flight (so no deadline of their own
# ended them). Then the write that clears BME must take one deadline (2.5 s),
# not one per channel or peer. The links to the peers that were waited for are
# down then, and the QEMU log names them. A peer is damped for 1 s, not longer:
# several channels that gave up on its connection count once (the log line of
# the refused connection says how long). Once the peers answer again, every
# channel copies to every peer, with a data check.
# The copies go to the closed high windows: a call with fast-mw too. The CALLER
# opens no window: closing it with BME would need a SYNC with the peers.
#
# Run: QNTB_OPTS_A=x-dma-no-deadline=on
#      QNTB_OPTS_<VM>=x-mute-calls=<abs path of out/share>/sync/mute  (the others)
#      scripts/run-fabric.sh <N> tests/f9-dmanet.sh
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
    for v in $ALL; do wait_file "$SYNC/$v.$1" 200 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}
now_ms() { bash -c 'echo $(( ${EPOCHREALTIME/./} / 1000 ))'; }

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); done
NP=$((N - 1)); K=$((2 * NP))
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
me_at() { if [ "$P" -lt "$1" ]; then echo "$P"; else echo $((P - 1)); fi; }   # our pidx at port $1
DL=2500
log "fabric: $ME port $P of $N, fast-mw $(cat $SHARE/fast-mw)"
[ $N -ge 3 ] || { fail "needs N >= 3"; log "RESULT: $FAILS failures"; exit 0; }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
echo Y > $D/link
up_all() {
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "$1: peer$i link not up"
        i=$((i + 1))
    done
}
up_all start

if [ $P != 0 ]; then            # a peer: pidx 0 is the CALLER
    echo 1048576 > $D/peer0/mw_trans$(me_at 0) || fail "mw_trans"
    barrier up
    barrier done
    echo 0 > $D/peer0/mw_trans$(me_at 0)
    echo N > $D/link
    rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
    log "RESULT: $FAILS failures"
    exit 0
fi

# ---- the CALLER: pidx i is port i + 1
insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"
L=/sys/kernel/debug/qntb_dmaload
cmd() { echo "$*" > $L/cmd || fail "qntb_dmaload: $*"; }
line() { grep "^$1 " $L/stat; }
reg() { bar0=$(($(sed -n 1p $DEV/resource | cut -d' ' -f1))); devmem $((bar0 + $1)) 32 $2; }
# config space COMMAND (offset 4), one byte at a time, the low one first
cmd_get() { od -An -tu2 -j4 -N2 $DEV/config | tr -d ' '; }
cmd_set() {
    printf "\\$(printf %o $(($1 & 0xff)))\\$(printf %o $(($1 >> 8)))" |
        dd of=$DEV/config bs=1 seek=4 count=2 conv=notrunc 2>/dev/null
}
: > $SHARE/expect-log.txt
barrier up

# <name> <channel:pidx>...
round() {
    name=$1; shift
    for c in 0 1 2 3; do cmd stop $c; done      # reads BAR0: before the mute
    touch $SYNC/mute; sleep 0.3
    peers=0
    for cp in "$@"; do
        c=${cp%:*}; i=${cp#*:}
        cmd start $c $((K - 1 - i)) 0 4096 1
        peers=$((peers | (1 << i)))
    done
    sleep 3.5
    for cp in "$@"; do
        c=${cp%:*}
        line "ch $c" | grep -q " run " || fail "$name: channel $c ended by itself: $(line "ch $c")"
    done
    com=$(cmd_get)
    t0=$(now_ms); cmd_set $((com & ~4)); t1=$(now_ms)
    cmd_set $com
    up=$(($(reg 0x810))); t2=$(now_ms)
    [ $((t1 - t0)) -ge $((DL - 300)) ] && [ $((t1 - t0)) -le $((DL + 700)) ] &&
        pass "$name: BME = 0 waited $((t1 - t0)) ms for $# chunks, one deadline" ||
        fail "$name: BME = 0 took $((t1 - t0)) ms for $# chunks, want $DL"
    [ $((up & peers)) = 0 ] && [ $((t2 - t1)) -lt 500 ] &&
        pass "$name: the links of the peers waited for are down (up mask $(printf %#x $up))" ||
        fail "$name: up mask $(printf %#x $up) after $((t2 - t1)) ms, want bits $(printf %#x $peers) clear"
    i=0; while [ $i -lt $NP ]; do
        if [ $((peers & (1 << i))) != 0 ]; then
            echo "$ME a DMA chunk to the peer port $((i + 1)) did not end within call-timeout-ms" >> $SHARE/expect-log.txt
            echo "$ME port $((i + 1)) missed a call deadline, taken back in (1000|[0-9]{1,3}) ms" >> $SHARE/expect-log.txt
        fi
        i=$((i + 1))
    done
    sleep 0.3
    rm -f "${SYNC:?}/mute"
    for cp in "$@"; do cmd stop ${cp%:*}; done
    # BME = 0 may have eaten the link interrupts: ask the device
    k=0; while [ $(($(reg 0x810))) != $(((1 << NP) - 1)) ] && [ $k -lt 100 ]; do k=$((k + 1)); sleep 0.1; done
    [ $k -lt 100 ] || fail "$name: the links did not come back"
    # an answer from each peer in time, so that its damping starts over (the
    # copies below make no call with fast-mw)
    i=0; while [ $i -lt $NP ]; do
        [ "$(cat $D/peer$i/spad0)" = 0xffffffff ] && fail "$name: peer$i does not answer again"
        i=$((i + 1))
    done
    ok=1
    i=0; while [ $i -lt $NP ]; do
        for c in 0 1 2 3; do cmd start $c $i $((c * 262144)) 262144 10; done
        for c in 0 1 2 3; do
            k=0; while line "ch $c" | grep -q " run " && [ $k -lt 100 ]; do k=$((k + 1)); sleep 0.1; done
            line "ch $c" | grep -q " done rounds 10 bad 0 " ||
                { ok=0; fail "$name: after it, channel $c to peer$i: $(line "ch $c")"; }
        done
        i=$((i + 1))
    done
    [ $ok = 1 ] && pass "$name: after it every channel copies to every peer, data correct"
}

round one 3:$((NP - 1))
round all 0:0 1:1 2:$((2 % NP)) 3:0

for c in 0 1 2 3; do cmd stop $c; done
barrier done
rmmod qntb_dmaload || fail "rmmod qntb_dmaload"
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
