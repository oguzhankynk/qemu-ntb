#!/bin/sh
# Fabric message registers through ntb_tool, every ordered pair of ports
# (runs under scripts/run-fabric.sh; needs tests/kmod built and devmem).
# - The msg ops: 4 registers, inbound status bits 3:0, outbound 19:16; bad
#   indexes are refused (ntb_linkrec badmsg). Reset state: MSG_MASK
#   0x000F000F, SRC all ones, no status.
# - Undeliverable: a message to a peer whose link is down, or to a DST that
#   names no peer (devmem), sets the outbound status bit at once; a down
#   peer is also named in PEER_DROP_MASK.
# - Every ordered pair: each port in turn sends all 4 registers to every
#   peer; the sender sees them delivered, each receiver finds the data and
#   the sender's pidx (msg<k>: "0x<data><-<pidx>") and 4 status bits.
# - A full register: a second message to it is not delivered (outbound bit
#   set), from the same and from another sender, and the first one stays;
#   once the receiver clears the bit, the next one is delivered.
# - Events: an unmasked message raises the message event (ntb_tool
#   msg_event); masked ones do not, and unmasking a pending bit raises it.
# - Link down: the inbound bits of the messages a peer sent are cleared
#   when its link goes down, the data and the source stay readable; that
#   peer, with its own link disabled, cannot send.
# With QNTB_OPTS=msg=off (out/share/qntb-opts) the device has no message
# registers: the msg ops are absent and ntb_tool makes no msg files.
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

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1; LAST=""
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); LAST=$v; done
NP=$((N - 1))
pidx_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 - 1)); fi; }
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
MSGOFF=0
grep -q 'msg=off' $SHARE/qntb-opts 2>/dev/null && MSGOFF=1
log "fabric: $ME port $P of $N, msg $([ $MSGOFF = 1 ] && echo off || echo on)"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_linkrec.ko || fail "modules"
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
command -v devmem > /dev/null || fail "no devmem in the guest (register checks)"
reg() { bar0=$(($(sed -n 1p $DEV/resource | cut -d' ' -f1))); devmem $((bar0 + $1)) 32 $2; }
LR=$(ls -d /sys/kernel/debug/ntb_linkrec/* | head -n 1)
r=$(cat $LR/badmsg)
if [ $MSGOFF = 1 ]; then
    want="0 0 0 -22 -22 -22 ffffffff ffffffff"
else
    want="4 f f0000 -22 -22 -22 ffffffff ffffffff"
fi
[ "$r" = "$want" ] && pass "msg ops and bad indexes: $r" || fail "msg ops: '$r', want '$want'"
rmmod ntb_linkrec || fail "rmmod ntb_linkrec"
modprobe ntb_tool || fail "modprobe ntb_tool"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)

if [ $MSGOFF = 1 ]; then
    f=$(($(reg 0x8)))
    [ $((f & 8)) = 0 ] && [ $(($(reg 0x840))) = 0 ] && pass "FEATURES $(hex $f) without MSG, MSG_COUNT 0" ||
        fail "FEATURES $(hex $f), MSG_COUNT $(reg 0x840)"
    ls $D | grep -q '^msg' && fail "ntb_tool made msg files: $(ls $D | grep '^msg' | tr '\n' ' ')" ||
        pass "no msg files"
    rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
    log "RESULT: $FAILS failures"
    exit 0
fi

sts() { echo $(($(cat $D/msg_sts))); }
# ---- reset state
f=$(($(reg 0x8)))
[ $((f & 8)) = 8 ] && [ $(($(reg 0x840))) = 4 ] && pass "FEATURES $(hex $f) with MSG, MSG_COUNT 4" ||
    fail "FEATURES $(hex $f), MSG_COUNT $(reg 0x840)"
m=$(($(reg 0x848)))
[ $m = $((0x000f000f)) ] && pass "MSG_MASK $(hex $m) after probe" || fail "MSG_MASK $(hex $m)"
ok=1; k=0; while [ $k -lt 4 ]; do
    [ $(($(reg $((0x854 + 8 * k))))) = $((0xffffffff)) ] || ok=0; k=$((k + 1))
done
[ $ok = 1 ] && pass "SRC all ones before the first message" || fail "SRC not all ones after reset"
[ $(sts) = 0 ] && pass "no message status after probe" || fail "msg_sts $(hex $(sts)) after probe"
[ $(($(cat $D/msg_inbits))) = 15 ] && [ $(($(cat $D/msg_outbits))) = $((0xf0000)) ] &&
    pass "msg_inbits 0xf, msg_outbits 0xf0000" ||
    fail "msg_inbits $(cat $D/msg_inbits), msg_outbits $(cat $D/msg_outbits)"

# ---- undeliverable: link down, DST names no peer
reg 0x824 0xffffffff
echo 1 > $D/peer0/msg0 || fail "msg write with the link down refused"
s=$(sts); dm=$(($(reg 0x824)))
[ $s = $((0x10000)) ] && [ $((dm & 1)) = 1 ] &&
    pass "a message with the link down failed at once ($(hex $s)), PEER_DROP_MASK $(hex $dm)" ||
    fail "message with the link down: msg_sts $(hex $s), PEER_DROP_MASK $(hex $dm)"
echo "c 0x10000" > $D/msg_sts
reg 0x878 99; reg 0x87c 5
s=$(sts)
[ $s = $((0x20000)) ] && pass "a message to DST 99 failed at once" || fail "message to DST 99: msg_sts $(hex $s)"
echo "c 0xf000f" > $D/msg_sts
[ $(sts) = 0 ] && pass "msg_sts cleared" || fail "msg_sts $(hex $(sts)) after clear"
reg 0x824 0xffffffff

echo Y > $D/link
i=0; while [ $i -lt $NP ]; do
    timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i link not up"
    i=$((i + 1))
done
barrier up

# ---- every ordered pair, one sender at a time (the receivers' registers
# are shared by all senders)
val() { echo $(( 0x6d000000 | ($1 << 16) | ($2 << 8) | $3 )); }   # <from> <to> <k>
S=0; while [ $S -lt $N ]; do
    barrier r$S-go
    if [ $P = $S ]; then
        i=0; while [ $i -lt $NP ]; do
            q=$(port_of $i); k=0
            while [ $k -lt 4 ]; do echo $(val $P $q $k) > $D/peer$i/msg$k || fail "write peer$i/msg$k"; k=$((k + 1)); done
            s=$(sts)
            [ $((s & 0xf0000)) = 0 ] && pass "port $P -> port $q: 4 messages delivered" ||
                fail "port $P -> port $q: msg_sts $(hex $s) after sending"
            echo "c 0xf0000" > $D/msg_sts
            i=$((i + 1))
        done
        barrier r$S-sent
    else
        barrier r$S-sent
        si=$(pidx_of $S); ok=1; s=$(sts)
        [ $s = 15 ] || { ok=0; fail "from port $S: msg_sts $(hex $s), want 0xf"; }
        k=0; while [ $k -lt 4 ]; do
            r=$(cat $D/msg$k); w=$(printf '0x%08x<-%d' $(val $S $P $k) $si)
            [ "$r" = "$w" ] || { ok=0; fail "from port $S: msg$k '$r', want '$w'"; }
            k=$((k + 1))
        done
        [ $ok = 1 ] && pass "port $S -> port $P: 4 messages, data and source pidx $si"
        echo "c 0xf" > $D/msg_sts
    fi
    barrier r$S-done
    S=$((S + 1))
done

# ---- a full register (port 0 -> port 1; port 2 as a second sender)
A=$((0x11110000)); B=$((0x22220000)); C=$((0x33330000))
if [ $P = 0 ]; then
    echo $A > $D/peer0/msg2; s1=$(sts)
    echo $B > $D/peer0/msg2; s2=$(sts)
    [ $((s1 & 0xf0000)) = 0 ] && [ $s2 = $((0x40000)) ] &&
        pass "full: the second message to a full register was not delivered" ||
        fail "full: msg_sts $(hex $s1) after the first, $(hex $s2) after the second"
    echo "c 0x40000" > $D/msg_sts
elif [ $P = 2 ]; then
    wait_file $SYNC/full-sent 60
    echo $C > $D/peer1/msg2; s=$(sts)
    [ $s = $((0x40000)) ] && pass "full: a message from another sender was not delivered either" ||
        fail "full: second sender msg_sts $(hex $s)"
    echo "c 0x40000" > $D/msg_sts
fi
[ $P = 0 ] && touch $SYNC/full-sent
barrier full1
if [ $P = 1 ]; then
    r=$(cat $D/msg2); s=$(sts)
    [ "$r" = "$(printf '0x%08x<-0' $A)" ] && [ $s = 4 ] &&
        pass "full: the first message stayed ($r)" || fail "full: msg2 '$r', msg_sts $(hex $s)"
    echo "c 0x4" > $D/msg_sts
fi
barrier full2
if [ $P = 0 ]; then
    echo $B > $D/peer0/msg2; s=$(sts)
    [ $((s & 0xf0000)) = 0 ] && pass "full: delivered once the receiver cleared the register" ||
        fail "full: msg_sts $(hex $s) after the clear"
fi
barrier full3
if [ $P = 1 ]; then
    r=$(cat $D/msg2)
    [ "$r" = "$(printf '0x%08x<-0' $B)" ] && pass "full: the new message arrived ($r)" || fail "full: msg2 '$r'"
    echo "c 0xf" > $D/msg_sts
fi
barrier full4

# ---- events and the mask (port 0 -> port 1)
if [ $P = 1 ]; then
    rm -f /tmp/ev1 /tmp/ev2
    echo "c 0x2" > $D/msg_mask || fail "msg_mask write"
    (timeout 15 sh -c "echo 0x2 > $D/msg_event" && touch /tmp/ev1) &
    sleep 0.5
    touch $SYNC/b.ev1
    wait_file /tmp/ev1 15 && pass "event: an unmasked message raised the message event" ||
        fail "event: no message event for an unmasked message"
    wait
    echo "c 0xf" > $D/msg_sts
    echo "s 0x2" > $D/msg_mask
    (timeout 15 sh -c "echo 0x5 > $D/msg_event" && touch /tmp/ev2) &
    sleep 0.5
    touch $SYNC/b.ev2
    wait_file $SYNC/a.ev2sent 30
    sleep 1
    [ ! -e /tmp/ev2 ] && [ $(sts) = 5 ] && pass "event: masked messages raised none (msg_sts 0x5)" ||
        fail "event: masked: event $([ -e /tmp/ev2 ] && echo raised || echo none), msg_sts $(hex $(sts))"
    echo "c 0x4" > $D/msg_mask
    wait_file /tmp/ev2 10 && pass "event: unmasking a pending bit raised the event" ||
        fail "event: no event after unmasking a pending bit"
    wait
    echo "s 0xf" > $D/msg_mask
    [ $(($(reg 0x848))) = $((0x000f000f)) ] && pass "event: MSG_MASK $(reg 0x848) again" ||
        fail "event: MSG_MASK $(reg 0x848)"
    echo "c 0xf" > $D/msg_sts
elif [ $P = 0 ]; then
    wait_file $SYNC/b.ev1 30
    echo 7 > $D/peer0/msg1
    wait_file $SYNC/b.ev2 30
    echo 8 > $D/peer0/msg0; echo 9 > $D/peer0/msg2
    touch $SYNC/a.ev2sent
    [ $(($(sts) & 0xf0000)) = 0 ] || fail "event: messages not delivered: $(hex $(sts))"
fi
barrier events

# ---- link down: the last port's message to port 0 loses its status bit
if [ "$ME" = "$LAST" ]; then
    echo $((0x44440000)) > $D/peer0/msg3
    touch $SYNC/$ME.sent3
    wait_file $SYNC/a.seen3 30
    echo N > $D/link
    timeout 30 sh -c "echo N > $D/peer0/link_event"
    reg 0x824 0xffffffff
    echo 1 > $D/peer0/msg0; s=$(sts); dm=$(($(reg 0x824)))
    [ $s = $((0x10000)) ] && [ $((dm & 1)) = 1 ] &&
        pass "own link disabled: a message failed at once, PEER_DROP_MASK $(hex $dm)" ||
        fail "own link disabled: msg_sts $(hex $s), PEER_DROP_MASK $(hex $dm)"
    echo "c 0xf000f" > $D/msg_sts; reg 0x824 0xffffffff
    touch $SYNC/$ME.down
    wait_file $SYNC/a.checked3 60
    echo Y > $D/link
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i not up again"
        i=$((i + 1))
    done
elif [ $P = 0 ]; then
    LI=$(pidx_of $NP)
    wait_file $SYNC/$LAST.sent3 30
    r=$(cat $D/msg3); s=$(sts); w=$(printf '0x%08x<-%d' $((0x44440000)) $LI)
    [ "$r" = "$w" ] && [ $s = 8 ] && pass "link down: port $NP's message arrived ($r)" ||
        fail "link down: msg3 '$r', msg_sts $(hex $s), want '$w' and 0x8"
    touch $SYNC/a.seen3
    timeout 30 sh -c "echo N > $D/peer$LI/link_event" || fail "link down: peer$LI stayed up"
    r=$(cat $D/msg3); s=$(sts)
    [ $s = 0 ] && [ "$r" = "$w" ] &&
        pass "link down: its status bit was cleared, data and source stay ($r)" ||
        fail "link down: msg_sts $(hex $s), msg3 '$r'"
    touch $SYNC/a.checked3
    timeout 60 sh -c "echo Y > $D/peer$LI/link_event" || fail "peer$LI not up again"
fi
barrier done
echo "c 0xf000f" > $D/msg_sts
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
