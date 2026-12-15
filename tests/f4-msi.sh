#!/bin/sh
# ntb_msi + ntb_msi_test on a fabric (runs under scripts/run-fabric.sh).
# TEST_ARGS: "stock" (default) loads the kernel's ntb_msi_test; "fix" loads
# ntb_msi_test-fix*.ko from the share (EXTRA_SHARE), a local fix that maps
# the doorbell bit (the sender's port number) through ntb_peer_port_idx()
# and unmasks the peer port bits.
# The stock module rings BIT(own port) and reads bit b as pidx b, with bits
# 0..N-2 unmasked. So at port P the peer with pidx P (port P + 1) is never
# found ready, bit N-1 is never unmasked, and a bit b > P makes it read the
# descriptors of pidx b, which is port b + 1. The test checks only what is
# certain: stock, pidx P never ready and every pidx below P ready (bit b <
# P is port b, which is pidx b); a pidx above P becomes ready only if port
# b + 1 has written its descriptors before port b rings, so it is only
# logged. Fix: every peer ready. Then every VM
# triggers every interrupt of every peer it found ready, through the MSI
# window (msi.c: the highest outbound window to that peer), and each VM
# checks that every interrupt fired once per such sender.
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

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); done
NP=$((N - 1))
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
MODE=$(cat $SHARE/test-args); MODE=${MODE:-stock}
IRQS=4
log "fabric: $ME port $P of $N, ntb_msi_test $MODE"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko || fail "modules"
if [ "$MODE" = fix ]; then
    insmod $(ls $SHARE/ntb_msi_test-fix*.ko | head -n 1) num_irqs=$IRQS || fail "insmod fixed ntb_msi_test"
else
    modprobe ntb_msi_test num_irqs=$IRQS || fail "modprobe ntb_msi_test"
fi
D=$(ls -d /sys/kernel/debug/ntb_msi_test/* | head -n 1)
[ -d "$D" ] || fail "no ntb_msi_test debugfs directory"

# wait until every peer that must be ready is (stock: pidx below P)
expect_ready() { [ "$MODE" = fix ] || [ "$1" -lt "$P" ]; }
t=0
while [ $t -lt 300 ]; do
    all=1; i=0
    while [ $i -lt $NP ]; do
        expect_ready $i && [ "$(cat $D/peer$i/ready)" != 1 ] && all=0
        i=$((i + 1))
    done
    [ $all = 1 ] && break
    sleep 0.1; t=$((t + 1))
done
sleep 2         # late doorbells would show up now
barrier settled

i=0; READY=""
while [ $i -lt $NP ]; do
    q=$(port_of $i); r=$(cat $D/peer$i/ready); c=$(cat $D/peer$i/count)
    p=$(cat $D/peer$i/port)
    log "INFO peer$i: port $p, ready $r, count $c"
    [ "$p" = "$q" ] || fail "peer$i port $p, want $q"
    if expect_ready $i; then
        [ "$r" = 1 ] && [ "$c" = $IRQS ] && pass "peer$i (port $q) ready, $c interrupts" ||
            fail "peer$i (port $q) ready $r, count $c"
    elif [ $i -gt $P ]; then
        log "INFO stock: peer$i (port $q) ready $r: needs port $q's descriptors before port $i rings"
    else
        [ "$r" = 0 ] && pass "stock: peer$i (port $q) never ready (its doorbell bit is read as another peer)" ||
            fail "stock: peer$i (port $q) ready $r"
    fi
    [ "$r" = 1 ] && READY="$READY $i"
    i=$((i + 1))
done
log "INFO ready peers (pidx):$READY"

# Trigger every interrupt of every ready peer once, one sender port after
# the other: two messages to the same vector that arrive together may be
# delivered as one interrupt (an MSI is not a counter), so senders must not
# overlap.
t=0
while [ $t -lt $N ]; do
    if [ $t = $P ]; then
        for i in $READY; do
            q=$(port_of $i); c=$(cat $D/peer$i/count); k=0
            while [ $k -lt $c ]; do echo $k > $D/peer$i/trigger || fail "trigger peer$i irq$k"; k=$((k + 1)); done
            echo $c > $SYNC/$ME.sent-$q
        done
        sleep 0.5       # MSI writes are posted
    fi
    barrier sent$t
    t=$((t + 1))
done
sleep 1

k=0
while [ $k -lt $IRQS ]; do
    want=0
    for v in $ALL; do
        [ -e $SYNC/$v.sent-$P ] && [ $(cat $SYNC/$v.sent-$P) -gt $k ] && want=$((want + 1))
    done
    got=$(cat $D/irq${k}_occurrences)
    [ "$got" = "$want" ] && pass "irq$k fired $got times, once per sender" ||
        fail "irq$k fired $got times, want $want"
    k=$((k + 1))
done
[ "$MODE" = fix ] && [ "$(ls $SYNC/*.sent-$P 2>/dev/null | wc -l)" != $NP ] &&
    fail "fix: only $(ls $SYNC/*.sent-$P 2>/dev/null | wc -l) of $NP peers triggered us"
barrier checked

rmmod ntb_msi_test && rmmod ntb_hw_qntb || fail "rmmod"
[ $FAILS = 0 ] && pass "modules removed"
log "RESULT: $FAILS failures"
