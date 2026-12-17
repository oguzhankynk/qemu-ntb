#!/bin/sh
# Damping of a peer that misses call deadlines, and what the first register
# read after a missed deadline says (runs under scripts/run-fabric.sh, N >= 2;
# needs tests/kmod built; see also f8-deadline.sh).
#
# One VM (MUTED: TEST_ARGS, default the last one) runs with x-mute-calls set
# to sync/<vm>.mute. While muted it answers no call and no message. Another
# one (CALLER: the first VM, or the last if MUTED is the first) sends it a
# message and reads MSG_STS and the link mask right after, in the kernel
# (ntb_msgtest). That read needs a SYNC, which misses the deadline. Checks:
# - the read says that the message was not delivered and that the link is
#   down, at once, not only when the connection's end has been handled;
# - dma: three misses in a row cost a damping wait of about 1, 2 and 4 s
#   (link down to link up), as MUTED stays muted. A DMA chunk to MUTED waits
#   each time too. It misses its deadline first, and the SYNC ends with the
#   connection: that is no answer and must not reset the damping. The copy
#   goes to the high window, which is not open, so it is a call with fast-mw
#   too;
# - then MUTED answers one message in time, and the waits start over;
# - plain: the same three misses without DMA;
# - replace: after a fourth miss (a wait of 8 s) MUTED is killed and started
#   again: the new device is another instance and is present again long
#   before that.
# With fast-mw the message itself waits for a SYNC, so the read after it comes
# too late to show a status that is updated late: run it with FAST_MW=off too.
# With MUTED = the first VM the CALLER is the end that connects.
#
# Run: QNTB_OPTS_<MUTED>=x-mute-calls=<abs path of out/share>/sync/<muted>.mute
#      [TEST_ARGS=<muted>] scripts/run-fabric.sh <N> tests/f8-damping.sh
ME="$1"
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
BOOT=$(cat $SYNC/$ME.boot)
FAILS=0
[ "$BOOT" = 1 ] && : > "$RES"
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
FIRST=${ALL%% *}; LAST=${ALL##* }
MUTED=$(cat $SHARE/test-args); MUTED=${MUTED:-$LAST}
CALLER=$FIRST; [ "$MUTED" = "$FIRST" ] && CALLER=$LAST
MUTE_FILE="${SYNC:?}/${MUTED:?}.mute"
N=0; P=-1; MP=-1
for v in $ALL; do
    [ "$v" = "$ME" ] && P=$N
    [ "$v" = "$MUTED" ] && MP=$N
    N=$((N + 1))
done
NP=$((N - 1))
MI=$MP; [ $MP -gt $P ] && MI=$((MP - 1))       # MUTED's pidx here
DL=2500
log "fabric: $ME port $P of $N boot $BOOT, caller $CALLER, muted $MUTED, fast-mw $(cat $SHARE/fast-mw)"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_msgtest.ko || fail "modules"
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
D=$(ls -d /sys/kernel/debug/ntb_msgtest/* | head -n 1)
reg() { bar0=$(($(sed -n 1p $DEV/resource | cut -d' ' -f1))); devmem $((bar0 + $1)) 32 $2; }
mask() { echo $((0x$(cat $D/link))); }
wait_mask() {       # <mask> <value> <seconds>
    k=0; while [ $(($(mask) & $1)) != $2 ]; do
        k=$((k + 1)); [ $k -gt $(($3 * 10)) ] && return 1; sleep 0.1
    done
}
echo Y > $D/link
if [ "$BOOT" = 1 ]; then
    wait_mask $(((1 << NP) - 1)) $(((1 << NP) - 1)) 60 || fail "links not up: $(cat $D/link)"
    barrier up
else
    touch $SYNC/$ME.back
fi

mark() { echo "f8-damping: $1" > /dev/kmsg; }
back_ms() {         # <marker>: ms from MUTED's link down to its link up
    dmesg | awk -v m="f8-damping: $1" -v d="peer $MI (port $MP): link down" \
                -v u="peer $MI (port $MP): link up" '
        function t(l) { sub(/^\[ */, "", l); sub(/\].*/, "", l); return l * 1000 }
        substr($0, length($0) - length(m) + 1) == m { s = 1; next }
        s && !dn && index($0, d) { dn = t($0); next }
        dn && index($0, u) { printf "%d\n", t($0) - dn; exit }'
}
# MUTED's high window: the message path even with fast-mw, as it is not open
dma_start() {
    c=1; while [ $c -lt $NP ]; do c=$((c * 2)); done
    l=$(sed -n 5p $DEV/resource)
    ws=$(( ($(echo $l | cut -d' ' -f2) - $(echo $l | cut -d' ' -f1) + 1) / c ))
    (insmod $SHARE/qntb_dmaclient.ko dev=$(basename $DEV) step=good bar=4 \
        off=$(((NP - 1 - MI) * ws)); rmmod qntb_dmaclient) > /dev/null 2>&1 &
    sleep 0.5
}
# <name> <dma: 0|1>: one missed deadline; the read after it must say so
miss() {
    mark "$1"
    [ $2 = 1 ] && dma_start
    echo "$MI 2 0x1234" > $D/send || fail "$1: send"
    set -- "$1" "$2" $(cat $D/send)
    ms=$(($5 / 1000)); lo=$((DL - 500 - $2 * 1000)); hi=$((DL + 1000))
    [ $ms -ge $lo ] && [ $ms -le $hi ] || fail "$1: message and read took $ms ms, want $lo..$hi"
    [ $((0x$3 & 0x40000)) != 0 ] && [ $((0x$4 & (1 << MI))) = 0 ] &&
        pass "$1: the first read after $ms ms: not delivered (sts 0x$3), link down (up mask 0x$4)" ||
        fail "$1: the first read after $ms ms: sts 0x$3, up mask 0x$4, want bit 18 set, bit $MI clear"
}
# <name> <damping ms>: MUTED is taken back after that wait, still muted. The
# other end tries every second, so up to a second more is fine.
taken_back() {
    wait_mask $((1 << MI)) $((1 << MI)) 40 || fail "$1: the link did not come back"
    sleep 0.2
    b=$(back_ms "$1"); lo=$(($2 - 100)); hi=$(($2 + 1600))
    [ -n "$b" ] && [ $b -ge $lo ] && [ $b -le $hi ] &&
        pass "$1: taken back after $b ms (damping $2 ms)" ||
        fail "$1: taken back after '$b' ms, want $lo..$hi"
}

if [ "$ME" = "$CALLER" ]; then
    : > $SHARE/expect-log.txt
    echo "$CALLER peer port $MP did not answer SYNC within call-timeout-ms" >> $SHARE/expect-log.txt
    for n in 1 2 3; do              # in each dma round it is the chunk that misses
        echo "$CALLER peer port $MP did not answer MW_WR within call-timeout-ms" >> $SHARE/expect-log.txt
    done
    echo "$CALLER port $MP is a new instance" >> $SHARE/expect-log.txt
    for kind in dma plain; do
        [ $kind = dma ] && dma=1 || dma=0
        touch "$MUTE_FILE"; sleep 0.2
        w=1000
        for n in 1 2 3; do
            miss $kind-$n $dma
            taken_back $kind-$n $w
            wait                    # the DMA client is done
            w=$((w * 2))
        done
        [ $kind = plain ] && break      # stays muted for the replace
        rm -f "${SYNC:?}/${MUTED:?}.mute"; sleep 0.2
        echo "$MI 2 0x5678" > $D/send; set -- $(cat $D/send)
        [ $((0x$1 & 0xf0000)) = 0 ] && [ $3 -lt 500000 ] &&
            pass "$MUTED answers again: delivered in $3 us" ||
            fail "$MUTED unmuted: sts 0x$1 after $3 us"
    done

    miss replace 0                  # damping: 8 s from now
    t0=$(now_ms)
    touch $SYNC/$MUTED.kill
    wait_file $SYNC/$MUTED.killed 20 || fail "replace: $MUTED was not killed"
    rm -f "${SYNC:?}/${MUTED:?}.mute"
    touch $SYNC/$MUTED.restart
    while [ $(($(reg 0x814) & (1 << MI))) = 0 ] && [ $(($(now_ms) - t0)) -lt 20000 ]; do
        sleep 0.1
    done
    t=$(($(now_ms) - t0))
    [ $t -lt 6500 ] && pass "replace: the new $MUTED was present after $t ms (damping was 8000 ms)" ||
        fail "replace: the new $MUTED was present after $t ms, want < 6500 (damping was 8000 ms)"
    wait_file $SYNC/$MUTED.back 60 || fail "replace: $MUTED did not boot"
    wait_mask $((1 << MI)) $((1 << MI)) 30 || fail "replace: the link did not come up"
    echo "$MI 2 0x9abc" > $D/send; set -- $(cat $D/send)
    [ $((0x$1 & 0xf0000)) = 0 ] && [ $3 -lt 500000 ] &&
        pass "replace: a message to the new $MUTED was delivered in $3 us" ||
        fail "replace: a message to the new $MUTED: sts 0x$1 after $3 us"
    touch $SYNC/caller-done
elif [ "$BOOT" != 1 ] || [ "$ME" != "$MUTED" ]; then
    wait_file $SYNC/caller-done 200 || fail "the caller did not finish"
else
    sleep 250                       # killed long before
    fail "$ME was not killed"
fi

barrier done
rmmod ntb_msgtest && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
