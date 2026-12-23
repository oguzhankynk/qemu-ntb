#!/bin/sh
# Stopping DMA channels under load (runs under scripts/run-fabric.sh, N = 2 to
# 4; needs tests/kmod built). Every VM opens its live low slot for each peer
# and drives its channels itself (tests/kmod/qntb_dmaload).
# - abort: three channels copy patterns to the peers and back, comparing
#   them, while the fourth is stopped (CTRL = 0) or reset in the middle of
#   copies from a window, until 200 copies were cut off: after a BAR0 read
#   nothing may be written any more, and without one, the next descriptor of
#   the channel must come after the abandoned chunk. The load must go on
#   undisturbed, with correct data. Channel 0 first, then channel 3, with a
#   read of MAGIC; then again with the other reads that must do as well:
#   PEER_SPAD (in fabric mode also after an invalid PEER_SEL, a write that
#   the device ignores) and an invalid (8-bit) access.
# - bme: one VM after the other (its own BME = 0 also refuses the peers' DMA)
#   clears BME while all its channels copy, until 200 were cut off: when the
#   config write is done nothing may be written any more, by any channel.
#   (The write outlasts a chunk on most hosts, so this would rarely notice a
#   device that does not wait; f9-dmanet times that wait.)
# - Then every channel works again, to every peer, with a data check.
# With fast-mw the copies to cut off are 1 MiB, one chunk through the mapping;
# without, 64 KiB, one MW_RD call.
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
me_at() { if [ "$P" -lt "$1" ]; then echo "$P"; else echo $((P - 1)); fi; }   # our pidx at port $1
FAST=$(cat $SHARE/fast-mw)
[ "$FAST" = on ] && LEN=1048576 || LEN=65536
log "fabric: $ME port $P of $N, fast-mw $FAST, copies of $LEN bytes"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"
L=/sys/kernel/debug/qntb_dmaload
cmd() { echo "$*" > $L/cmd || fail "qntb_dmaload: $*"; }
line() { grep "^$1 " $L/stat; }
echo Y > $D/link
i=0; while [ $i -lt $NP ]; do
    timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i link not up"
    echo 4194304 > $D/peer$i/mw_trans$(me_at $(port_of $i)) || fail "peer$i mw_trans"
    i=$((i + 1))
done
barrier up

# field <line> <name>: the word after <name>
field() { echo "$1" | awk -v n="$2" '{ for (i = 1; i < NF; i++) if ($i == n) { print $(i + 1); exit } }'; }

# ---- abort under load: low window o reaches pidx o. <channel to stop> <read>
READS="MAGIC PEER_SPAD PEER_SPAD-after-an-invalid-PEER_SEL 8-bit"
abort_on() {
    W="abort $1, $(echo $READS | cut -d' ' -f$(($2 + 1)))"
    for c in 0 1 2 3; do
        [ $c = $1 ] || cmd start $c $((c % NP)) $((1048576 + c * 262144)) 262144 0
    done
    cmd abort $1 0 0 $LEN 200 $2
    for c in 0 1 2 3; do
        [ $c = $1 ] && continue
        s=$(line "ch $c"); r=$(field "$s" rounds)
        case "$s" in *" run "*) ;; *) fail "$W: the load on channel $c ended: $s"; continue ;; esac
        [ "$(field "$s" bad)" = 0 ] && [ "$r" -ge 10 ] && pass "$W: channel $c copied on, $r rounds, data correct" ||
            fail "$W: the load on channel $c: $s"
    done
    s=$(line abort); cut=$(field "$s" cut)
    [ "$(field "$s" fail)" = 0 ] && [ "$cut" -ge 200 ] &&
        pass "$W: $(field "$s" abort) rounds, $cut copies cut off" || fail "$W: $s"
    [ "$(field "$s" late)" = 0 ] && pass "$W: nothing written after the BAR0 read" ||
        fail "$W: written after the BAR0 read in $(field "$s" late) rounds"
    [ "$(field "$s" order)" = 0 ] && pass "$W: the next copy came after the abandoned chunk" ||
        fail "$W: the abandoned chunk overwrote the next copy in $(field "$s" order) rounds"
    for c in 0 1 2 3; do [ $c = $1 ] || cmd stop $c; done
}
abort_on 0 0
abort_on 3 0
abort_on 0 1
abort_on 3 2
abort_on 0 3
barrier aborted

# ---- BME = 0 with every channel busy, one VM at a time
for v in $ALL; do
    if [ $v = $ME ]; then
        cmd bme 0 0 $LEN 200
        s=$(line bme); cut=$(field "$s" cut)
        [ "$(field "$s" fail)" = 0 ] && [ "$cut" -ge 200 ] &&
            pass "bme: $(field "$s" bme) rounds, $cut copies cut off" || fail "bme: $s"
        [ "$(field "$s" late)" = 0 ] && pass "bme: nothing written once BME was 0" ||
            fail "bme: $(field "$s" late) copies written after BME was 0"
    fi
    barrier bme-$v
done

# ---- every channel still works
i=0; while [ $i -lt $NP ]; do
    for c in 0 1 2 3; do cmd start $c $i $((c * 262144)) 262144 20; done
    for c in 0 1 2 3; do
        k=0; while line "ch $c" | grep -q " run " && [ $k -lt 100 ]; do k=$((k + 1)); sleep 0.1; done
        s=$(line "ch $c")
        case "$s" in *" done rounds 20 bad 0 "*) ;; *) fail "after: channel $c to peer$i: $s" ;; esac
    done
    i=$((i + 1))
done
[ $FAILS = 0 ] && pass "after: every channel copies to every peer, data correct"
barrier done
rmmod qntb_dmaload || fail "rmmod qntb_dmaload"
i=0; while [ $i -lt $NP ]; do echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i)); i=$((i + 1)); done
barrier closed
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
