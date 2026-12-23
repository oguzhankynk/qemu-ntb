#!/bin/sh
# One BAR0 read while two peers are stopped (runs under scripts/run-fabric.sh,
# N = 4; needs tests/kmod built). VMs c and d are stopped (SIGSTOP) with
# unanswered traffic: DMA chunks, and a peer scratchpad write that the read has
# to wait for; then VM a stops the DMA channels to them and reads BAR0 once.
# Required: the read takes at most (2 + 1) x call-timeout-ms, and so does each
# of the writes before it. d is stopped 0 to 1.9 s after c: a silent peer is
# given up after 2 s, so peers that stop together cost little more than one.
# With fast-mw no window is opened (TEST_ARGS=open: they are): while one is
# live the write itself waits for the peer, and the read has nothing to do.
# TEST_ARGS=spad: the read is a PEER_SPAD read that asks d (4 and 8 bytes in
# turn), while c is owed a DMA chunk, or a SYNC too. So it waits first in its
# barrier, for c, and then for d's answer: the same limit, and at least one
# read must really have waited for both.
ME="$1"
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
BOOT=$(cat $SYNC/$ME.boot)
FAILS=0
if [ "$BOOT" = 1 ]; then : > "$RES"; else FAILS=$(grep -c '^FAIL' "$RES"); fi
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }
ok()   { rc=$1; shift; if [ "$rc" = 0 ]; then pass "$*"; else fail "$*"; fi; }
wait_file() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ $i -gt $(($2 * 50)) ] && return 1; sleep 0.02; done; }
barrier() {
    touch "$SYNC/$ME.$1"
    for v in $ALL; do wait_file "$SYNC/$v.$1" 120 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}
# field <line> <name>: the word after <name>
field() { echo "$1" | awk -v n="$2" '{ for (i = 1; i < NF; i++) if ($i == n) { print $(i + 1); exit } }'; }

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1; LAST=""
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); LAST=$v; done
NP=$((N - 1)); FIRST=${ALL%% *}
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
me_at() { if [ "$P" -lt "$1" ]; then echo "$P"; else echo $((P - 1)); fi; }   # our pidx at port $1
FAST=$(cat $SHARE/fast-mw); LINK=$(cat $SHARE/link-mode); LINK=${LINK:-fabric}
[ "$FAST" = on ] && LEN=1048576 || LEN=65536        # one chunk
DL=$(sed -n 's/.*call-timeout-ms=\([0-9]*\).*/\1/p' $SHARE/qntb-opts)
[ -n "$DL" ] || { [ $LINK = fabric ] && DL=2500 || DL=0; }

L=/sys/kernel/debug/qntb_dmaload
cmd() { echo "$*" > $L/cmd || { fail "qntb_dmaload: $*"; return 1; }; }
line() { grep "^$1 " $L/stat; }
load_driver() {
    modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
    D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
    DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
    echo Y > $D/link
}
up_all() {
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "$1: peer$i link not up"
        i=$((i + 1))
    done
}
windows() {
    i=0; while [ $i -lt $NP ]; do
        echo 4194304 > $D/peer$i/mw_trans$(me_at $(port_of $i)) || fail "peer$i mw_trans"
        i=$((i + 1))
    done
}
# every channel copies to every peer and back, with a data check: <what>
check_copies() {
    good=0; i=0; while [ $i -lt $NP ]; do
        for c in 0 1 2 3; do cmd start $c $i $((c * 262144)) 262144 20; done
        for c in 0 1 2 3; do
            k=0; while line "ch $c" | grep -q " run " && [ $k -lt 200 ]; do k=$((k + 1)); sleep 0.1; done
            s=$(line "ch $c")
            case "$s" in *" done rounds 20 bad 0 "*) good=$((good + 1)) ;; *) fail "$1: channel $c to peer$i: $s" ;; esac
        done
        i=$((i + 1))
    done
    [ $good = $((4 * NP)) ] && pass "$1: every channel copies to every peer and back, data correct"
}
OPEN=$(cat $SHARE/test-args); SPAD=0
[ "$OPEN" = spad ] && SPAD=1 && OPEN=""
[ "$FAST" = off ] && [ $SPAD = 0 ] && OPEN=open
LEN=65536
log "$LINK: $ME port $P of $N, fast-mw $FAST, deadline $DL ms, windows ${OPEN:-closed}, $([ $SPAD = 1 ] && echo PEER_SPAD || echo MAGIC)"
[ $N = 4 ] || { fail "needs N = 4"; log "RESULT: $FAILS failures"; exit 0; }
load_driver
up_all start
[ "$OPEN" = open ] && windows
barrier up
STEPS="0 0 500 1000 1500 1800 1900 $((DL * 4 / 5))"
if [ "$ME" != a ]; then
    r=0; for st in $STEPS; do
        wait_file $SYNC/read-$r 200 || fail "round $r: no read"
        up_all "round $r"
        barrier again-$r
        r=$((r + 1))
    done
else
    insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"
    LIM=$((3 * DL)); worst=0; wworst=0
    r=0; for st in $STEPS; do
        rm -f "${SYNC:?}/c.paused" "${SYNC:?}/d.paused" "${SYNC:?}/c.resumed" "${SYNC:?}/d.resumed"
        # pidx 0 = b, 1 = c, 2 = d; low window o reaches pidx o, high one 5 - o
        if [ "$OPEN" = open ]; then
            cmd flood 0 1 0 $LEN; cmd flood 1 2 0 $LEN; cmd flood 2 1 $LEN $LEN; cmd flood 3 2 $LEN $LEN
            sleep 0.3
        fi
        echo $st > $SYNC/stop.tmp; mv $SYNC/stop.tmp $SYNC/d.stop; touch $SYNC/c.stop
        wait_file $SYNC/c.paused 60 && wait_file $SYNC/d.paused 60 || fail "round $r: c or d not stopped"
        # the closed high windows: every copy is a call
        # (not to d while it still runs: it would refuse, and the interrupt for
        # that error makes the driver read BAR0 before we do)
        READ="read1 15"; what=""
        if [ $SPAD = 1 ]; then
            cmd flood 0 4 0 $LEN
            # posted writes to nobody or to c; 4 or 8 bytes of d's scratchpads
            READ="read1 15 $((r % 2 * 2)) $((r / 2 % 2 * 4 + 4)) 2"; what=" ($READ)"
        elif [ $FAST = on ]; then
            cmd flood 0 4 0 $LEN
            [ $st = 0 ] && cmd flood 1 3 0 $LEN
        fi
        n=$(grep -c '^ch .* run ' $L/stat)
        cmd $READ; s=$(line read1); w=$(field "$s" write); t=$(field "$s" read)
        cmd $READ; s2=$(line read1); w2=$(field "$s2" write); t2=$(field "$s2" read)
        log "INFO round $r: d stopped $st ms after c, $n channels busy$what: write $w ms, read $t ms; again: write $w2, read $t2"
        for x in $t $t2; do [ $x -gt $worst ] && worst=$x; done
        for x in $w $w2; do [ $x -gt $wworst ] && wworst=$x; done
        sleep 2.5
        touch $SYNC/c.cont $SYNC/d.cont
        wait_file $SYNC/c.resumed 60 && wait_file $SYNC/d.resumed 60 || fail "round $r: c or d not continued"
        for c in 0 1 2 3; do cmd stop $c; done
        touch $SYNC/read-$r
        up_all "round $r"
        barrier again-$r
        r=$((r + 1))
    done
    ok $([ $worst -le $LIM ]; echo $?) "the longest BAR0 read with two stopped peers: $worst ms (limit $LIM)"
    ok $([ $wworst -le $LIM ]; echo $?) "the longest write before it: $wworst ms (limit $LIM)"
    ok $([ $((worst + wworst)) -ge 300 ]; echo $?) "the accesses did wait for a stopped peer"
    if [ $SPAD = 1 ]; then
        one=$((DL < 2000 ? DL : 2000))
        ok $([ $worst -ge $((one * 3 / 2)) ]; echo $?) "one read waited for c in its barrier and for d's answer (one wait: $one ms)"
    fi
    rmmod qntb_dmaload || fail "rmmod qntb_dmaload"
fi
barrier done
if [ "$OPEN" = open ]; then
    i=0; while [ $i -lt $NP ]; do echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i)); i=$((i + 1)); done
fi
barrier closed
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
