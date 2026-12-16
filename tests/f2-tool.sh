#!/bin/sh
# Fabric scratchpads and doorbells through ntb_tool, every ordered pair of
# ports (runs under scripts/run-fabric.sh; needs tests/kmod built).
# - The peer scratchpad ops refuse a bad index (ntb_linkrec badidx), and a
#   peer whose link is down reads all ones at once.
# - Every VM P writes two slots of its own in the scratchpads of every peer
#   Q through peer<pidx>/spad and reads them back from Q; Q then finds them
#   in its own scratchpads. A read through peer<pidx> reaches that peer
#   only: each Q keeps a value of its own in spad 48.
# - Peer doorbells: the bits P rings (one in each 32-bit half) reach every
#   peer, and never P itself.
# - A peer whose link is down (the last VM disables its link): reads all
#   ones without waiting, its scratchpads are not written, and the
#   doorbells rung meanwhile reach the other peers but never reach it, not
#   even after its link is up again. With its own link disabled, the last
#   VM rings a doorbell: it reaches nobody, so DEV_STATUS.PEER_DROP and
#   every peer's PEER_DROP_MASK bit are set (devmem). A doorbell that
#   reaches at least one peer sets no PEER_DROP; with two ports, the other
#   one's doorbell reaches nobody and sets it, with the down peer's bit.
#   Only the sender side is tested here: the senders have seen the link go
#   down, so they send nothing. The target-side checks (SPEC 6.4: a
#   disabled target drops what still arrives; 13.7: acceptance numbers)
#   would need a write in flight while the target disables, which a shell
#   test cannot time.
# - Stale bits: doorbell bits pending in DB_STATUS are gone after the
#   driver is removed and loaded again, and bits rung while the driver was
#   away never arrive.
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
# ms since an arbitrary start (bash is in the guest image; busybox date has no ms)
now_ms() { bash -c 'echo $(( ${EPOCHREALTIME/./} / 1000 ))'; }

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1; LAST=""
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); LAST=$v; done
NP=$((N - 1))
pidx_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 - 1)); fi; }
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
STALE=$(echo $ALL | cut -d' ' -f2)     # port 1 reloads its driver
log "fabric: $ME port $P of $N"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_linkrec.ko || fail "modules"
LR=$(ls -d /sys/kernel/debug/ntb_linkrec/* | head -n 1)
r=$(cat $LR/badidx)
[ "$r" = "ffffffff ffffffff ffffffff -22 -22 -22" ] && pass "bad peer/spad index: $r" ||
    fail "bad peer/spad index: $r"
rmmod ntb_linkrec || fail "rmmod ntb_linkrec"
modprobe ntb_tool || fail "modprobe ntb_tool"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)

v=$(cat $D/db_valid_mask)
ok=1; k=0; while [ $k -lt $N ]; do [ $(( (v >> k) & 1 )) = 1 ] || ok=0; k=$((k + 1)); done
[ $ok = 1 ] && pass "db_valid_mask $v has a bit for every port" || fail "db_valid_mask $v"
[ "$(cat $D/db)" = 0x0 ] && pass "db clear after probe" || fail "db after probe: $(cat $D/db)"

# every peer is down: all ones, at once
check_down_read() {     # <pidx> <what>
    t0=$(now_ms); r=$(cat $D/peer$1/spad0); t1=$(now_ms)
    [ "$r" = 0xffffffff ] && [ $((t1 - t0)) -lt 500 ] &&
        pass "$2: peer$1 spad reads all ones ($((t1 - t0)) ms)" ||
        fail "$2: peer$1 spad read $r in $((t1 - t0)) ms"
}
i=0; while [ $i -lt $NP ]; do check_down_read $i "link disabled"; i=$((i + 1)); done

echo $((0xb000 + P)) > $D/spad48
echo Y > $D/link
i=0; while [ $i -lt $NP ]; do
    timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i link not up"
    i=$((i + 1))
done
barrier up

# ---- scratchpads, every ordered pair
val() { echo $(( 0x5a000000 | ($1 << 16) | ($2 << 8) | $3 )); }   # <from> <to> <slot>
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); ok=1
    for k in $P $((16 + P)); do
        v=$(val $P $q $k)
        echo $v > $D/peer$i/spad$k || ok=0
        r=$(($(cat $D/peer$i/spad$k)))
        [ "$r" = "$v" ] || { ok=0; fail "peer$i (port $q) spad$k read back $(hex $r), want $(hex $v)"; }
    done
    r=$(($(cat $D/peer$i/spad48)))
    [ "$r" = $((0xb000 + q)) ] || { ok=0; fail "peer$i spad48 $(hex $r), want port $q's $(hex $((0xb000 + q)))"; }
    [ $ok = 1 ] && pass "port $P -> port $q (peer$i): spads written and read back"
    i=$((i + 1))
done
barrier spads
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); ok=1
    for k in $q $((16 + q)); do
        r=$(($(cat $D/spad$k))); v=$(val $q $P $k)
        [ "$r" = "$v" ] || { ok=0; fail "spad$k $(hex $r), want $(hex $v) from port $q"; }
    done
    [ $ok = 1 ] && pass "port $q -> port $P: local spads hold what port $q wrote"
    i=$((i + 1))
done

# ---- doorbells: one bit in each half per sender; a db read flushes them
dbits() { echo $(( (1 << (8 + $1)) | (1 << (40 + $1)) )); }
echo "s $(dbits $P)" > $D/peer_db || fail "peer_db write"
cat $D/db > /dev/null
barrier rang
want=0
i=0; while [ $i -lt $NP ]; do want=$((want | $(dbits $(port_of $i)))); i=$((i + 1)); done
db=$(($(cat $D/db)))
[ $db = $want ] && pass "db $(hex $db): the bits of every peer, none of our own" ||
    fail "db $(hex $db), want $(hex $want)"
echo "c $db" > $D/db
[ "$(cat $D/db)" = 0x0 ] && pass "db cleared" || fail "db after clear: $(cat $D/db)"
barrier dbdone

# ---- a peer that is down: the last VM disables its link
if [ "$ME" = "$LAST" ]; then
    echo N > $D/link
    i=0; while [ $i -lt $NP ]; do check_down_read $i "own link down"; i=$((i + 1)); done
    # a doorbell with our link disabled is dropped for every peer
    bar0=$(($(sed -n 1p $(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)/resource | cut -d' ' -f1)))
    if ! command -v devmem > /dev/null; then
        fail "no devmem for the PEER_DROP check"
    else
        devmem $((bar0 + 0xc)) 32 0xffffffff; devmem $((bar0 + 0x824)) 32 0xffffffff
        echo "s $((1 << (24 + P)))" > $D/peer_db || fail "peer_db write"
        st=$(($(devmem $((bar0 + 0xc)) 32))); dm=$(($(devmem $((bar0 + 0x824)) 32)))
        all=$(( (1 << NP) - 1 ))
        [ $((st & 2)) = 2 ] && [ $dm = $all ] &&
            pass "doorbell with the link disabled: PEER_DROP set, PEER_DROP_MASK $(hex $dm)" ||
            fail "doorbell with the link disabled: DEV_STATUS $(hex $st), PEER_DROP_MASK $(hex $dm), want PEER_DROP and $(hex $all)"
        devmem $((bar0 + 0xc)) 32 0xffffffff; devmem $((bar0 + 0x824)) 32 0xffffffff
    fi
    touch $SYNC/$ME.disabled
    barrier downdone
    echo Y > $D/link
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i link not up again"
        i=$((i + 1))
    done
    barrier up2
    db=$(($(cat $D/db)))
    [ $db = 0 ] && pass "no doorbell arrived from the time the link was down" ||
        fail "db $(hex $db) after the link was down"
    ok=1; i=0; while [ $i -lt $NP ]; do
        q=$(port_of $i); r=$(($(cat $D/spad$q)))
        [ "$r" = "$(val $q $P $q)" ] || { ok=0; fail "spad$q $(hex $r) changed while the link was down"; }
        i=$((i + 1))
    done
    [ $ok = 1 ] && pass "no scratchpad written while the link was down"
else
    VI=$(pidx_of $NP)
    wait_file $SYNC/$LAST.disabled 60
    timeout 60 sh -c "echo N > $D/peer$VI/link_event" || fail "peer$VI ($LAST) not down"
    check_down_read $VI "peer disabled its link"
    echo $((0xdead)) > $D/peer$VI/spad$P || fail "write to a down peer refused"
    bar0=$(($(sed -n 1p $(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)/resource | cut -d' ' -f1)))
    command -v devmem > /dev/null || fail "no devmem for the PEER_DROP check"
    devmem $((bar0 + 0xc)) 32 0xffffffff; devmem $((bar0 + 0x824)) 32 0xffffffff
    echo "s $((1 << (56 + P)))" > $D/peer_db || fail "peer_db write"
    cat $D/db > /dev/null
    st=$(($(devmem $((bar0 + 0xc)) 32))); dm=$(($(devmem $((bar0 + 0x824)) 32)))
    if [ $N -gt 2 ]; then
        [ $((st & 2)) = 0 ] && [ $dm = 0 ] &&
            pass "a doorbell that reaches the other peers sets no PEER_DROP" ||
            fail "doorbell to the up peers: DEV_STATUS $(hex $st), PEER_DROP_MASK $(hex $dm), want neither"
    else
        [ $((st & 2)) = 2 ] && [ $dm = $((1 << VI)) ] &&
            pass "a doorbell that reaches no peer (the only one is down) sets PEER_DROP, mask $(hex $dm)" ||
            fail "doorbell to no peer: DEV_STATUS $(hex $st), PEER_DROP_MASK $(hex $dm), want PEER_DROP and $(hex $((1 << VI)))"
    fi
    devmem $((bar0 + 0xc)) 32 0xffffffff; devmem $((bar0 + 0x824)) 32 0xffffffff
    barrier downdone
    timeout 60 sh -c "echo Y > $D/peer$VI/link_event" || fail "peer$VI ($LAST) not up again"
    barrier up2
    # the other up peers did get the doorbells
    want=0; i=0; while [ $i -lt $NP ]; do
        q=$(port_of $i); [ $q = $NP ] || want=$((want | (1 << (56 + q)))); i=$((i + 1))
    done
    db=$(($(cat $D/db)))
    [ $db = $want ] && pass "doorbells rung while port $NP was down reached the others: $(hex $db)" ||
        fail "db $(hex $db), want $(hex $want)"
    echo "c $db" > $D/db
fi
barrier downchecked

# ---- stale bits: the second VM reloads its driver
echo "s $((1 << (48 + P)))" > $D/peer_db
cat $D/db > /dev/null
barrier stale
if [ "$ME" = "$STALE" ]; then
    want=0; i=0; while [ $i -lt $NP ]; do want=$((want | (1 << (48 + $(port_of $i))))); i=$((i + 1)); done
    db=$(($(cat $D/db)))
    [ $db = $want ] && pass "pending before the reload: $(hex $db)" || fail "db $(hex $db), want $(hex $want)"
    rmmod ntb_tool && rmmod ntb_hw_qntb || fail "rmmod"
    touch $SYNC/$ME.unloaded
    wait_file $SYNC/rang-unloaded.done 60     # the others ring meanwhile
    insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "reload"
    D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
    [ "$(cat $D/db)" = 0x0 ] && pass "db clear after the reload" || fail "db after reload: $(cat $D/db)"
    echo Y > $D/link
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i link not up after reload"
        i=$((i + 1))
    done
    barrier reloaded
    [ "$(cat $D/db)" = 0x0 ] && pass "no doorbell from the time the driver was away" ||
        fail "db after the reload and link up: $(cat $D/db)"
else
    wait_file $SYNC/$STALE.unloaded 60 || fail "$STALE did not unload"
    SI=$(pidx_of 1)
    timeout 60 sh -c "echo N > $D/peer$SI/link_event" || fail "peer$SI ($STALE) not down"
    echo "s $((1 << (52 + P)))" > $D/peer_db
    cat $D/db > /dev/null
    touch $SYNC/rang-unloaded.$ME
    if [ "$P" = 0 ]; then
        for v in $ALL; do [ "$v" = "$STALE" ] || wait_file $SYNC/rang-unloaded.$v 60; done
        touch $SYNC/rang-unloaded.done
    fi
    barrier reloaded
fi
echo "c $(cat $D/db)" > $D/db
barrier done
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
