#!/bin/sh
# A message behind earlier window writes (runs under scripts/run-fabric.sh;
# needs tests/kmod built). Every port in turn sends to every peer: in each
# round it fills a 4 KiB window with the round number and then sends that
# number in a message. The receiver compares the whole window in its message
# interrupt, before anything else (ntb_msgtest): a message must never
# overtake the writes before it (SPEC 13), with direct stores (fast-mw) or
# without. TEST_ARGS: rounds per pair (default 50).
# Then the same for 8 times as many rounds per pair with the receiver polling
# MSG_STS in the kernel: that sees a message within microseconds, when a
# write that it had overtaken would still be on its way. The interrupt comes
# too late for that: those rounds check delivery through the event only.
#
# TEST_ARGS=refused: a message that the target refuses (MSG_ACK status 2).
# VM b disables its link, and VM a, which applies that late, still sends: the
# message goes out, b refuses it, and a's first read of MSG_STS says "not
# delivered". Needs
#   QNTB_OPTS_A=state-lag-ms=4000 QNTB_OPTS_B=link-dwell-ms=0
# (with a hold-off, b's STATE takes a's link down at once).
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

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); done
NP=$((N - 1))
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
ARG=$(cat $SHARE/test-args)
FAST=$(cat $SHARE/fast-mw 2>/dev/null)
log "fabric: $ME port $P of $N, fast-mw $FAST, args '$ARG'"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_msgtest.ko || fail "modules"
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
D=$(ls -d /sys/kernel/debug/ntb_msgtest/* | head -n 1)
reg() { bar0=$(($(sed -n 1p $DEV/resource | cut -d' ' -f1))); devmem $((bar0 + $1)) 32 $2; }
echo Y > $D/link
k=0; while [ $((0x$(cat $D/link))) != $(((1 << NP) - 1)) ]; do
    k=$((k + 1)); [ $k -gt 600 ] && { fail "links not up: $(cat $D/link)"; break; }; sleep 0.1
done
barrier up

if [ "$ARG" = refused ]; then
    if [ "$ME" = b ]; then
        reg 0x824 0xffffffff
        echo N > $D/link
        touch $SYNC/b.disabled
        wait_file $SYNC/a.sent 30 || fail "a did not send"
        s=$(($(reg 0x844))); dm=$(($(reg 0x824)))
        [ $((s & 4)) = 0 ] && [ $((dm & 1)) = 1 ] &&
            pass "refused: not stored, PEER_DROP_MASK names the sender" ||
            fail "refused: MSG_STS $(printf %#x $s), PEER_DROP_MASK $(printf %#x $dm)"
    elif [ "$ME" = a ]; then
        wait_file $SYNC/b.disabled 60 || fail "b did not disable its link"
        echo "0 2 0x77" > $D/send || fail "send"
        set -- $(cat $D/send)
        touch $SYNC/a.sent
        [ $((0x$1 & 0x40000)) != 0 ] && [ $((0x$2 & 1)) = 1 ] &&
            pass "refused: the first read says not delivered (sts 0x$1) with the link still up here" ||
            fail "refused: sts 0x$1, up mask 0x$2, want bit 18 and bit 0"
    fi
else
    R=${ARG:-50}; PR=$((R * 8))
    S=0; while [ $S -lt $N ]; do
        if [ $P = $S ]; then
            j=0; while [ $j -lt $NP ]; do
                echo "$j $R" > $D/order || fail "order: peer $j: error"
                [ "$(cat $D/order)" = "$R 0" ] &&
                    pass "port $P -> port $(port_of $j): $R messages, the window was complete at each" ||
                    fail "port $P -> port $(port_of $j): rounds and bad ones: $(cat $D/order), want $R 0"
                j=$((j + 1))
            done
        fi
        barrier sent$S
        # the same with the receiver polling, one pair after the other
        T=0; while [ $T -lt $N ]; do
            if [ $T != $S ] && [ $P = $T ]; then
                echo $PR > $D/poll &
                while [ "$(cat $D/poll)" != 1 ] && kill -0 $! 2>/dev/null; do :; done
                touch $SYNC/polling$S-$T
                wait $! || fail "port $S -> port $T, polled: not all messages came"
            elif [ $T != $S ] && [ $P = $S ]; then
                wait_file $SYNC/polling$S-$T 60 || fail "port $T does not poll"
                j=$T; [ $T -gt $P ] && j=$((T - 1))
                echo "$j $PR" > $D/order || fail "order, polled: peer $j: error"
                [ "$(cat $D/order)" = "$PR 0" ] &&
                    pass "port $S -> port $T, polled: $PR messages, the window was complete at each" ||
                    fail "port $S -> port $T, polled: rounds and bad ones: $(cat $D/order), want $PR 0"
            fi
            T=$((T + 1))
        done
        barrier polled$S
        S=$((S + 1))
    done
    want=$(((R + PR) * NP))
    [ "$(cat $D/rx)" = "$want 0" ] && pass "received $want messages, none early" ||
        fail "received and early: $(cat $D/rx), want $want 0"
fi
barrier done
rmmod ntb_msgtest && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
