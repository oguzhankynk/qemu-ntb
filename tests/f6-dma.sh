#!/bin/sh
# DMA to a peer that stalls or goes away while other channels copy to other
# peers (runs under scripts/run-fabric.sh, N = 3 or 4; needs tests/kmod built;
# f6-stall.sh is the same without DMA). Every VM opens its live low slot for
# each peer; the VMs that keep running copy patterns to the peers and back,
# comparing them, with tests/kmod/qntb_dmaload. The last VM is the victim.
#
# Default: the harness stops the victim's QEMU (SIGSTOP), twice.
# - engine: no guest reads BAR0 meanwhile, so the times are those of the DMA
#   engine. One channel copies to the victim's low window; another one starts
#   a copy into its closed high window once it is stopped: a call to the
#   victim with fast-mw too. Both must end with the peer error within the
#   deadline (2.5 s, 0.5 s slack) of their last progress. No channel to
#   another peer may stand still for 0.5 s, and its data must be right.
#   After SIGCONT the link comes back and copies to the victim work.
# - reads: the same, while the guest reads BAR0 all the time. A read waits for
#   the victim, with the BQL held, so the guest can't feed its channels
#   either. A stopped victim is given up after 2 s of silence, and one read
#   pays that once: none may take more than 3 s. (The deadline itself can't
#   show here; TEST_ARGS=mute does that for channels, f8-deadline.sh and
#   f8-twostall.sh for reads.)
# TEST_ARGS=kill: the victim's QEMU is killed while three channels copy to it:
#   each must end with the peer error within 1 s, the fourth goes on. Then the
#   victim starts again, and copies to it work.
# TEST_ARGS=mute: the victim runs with the test-only property x-mute-calls and
#   answers no call for a while, but its keepalives go on. In each round three
#   channels start a copy into its closed high window in the same moment:
#   every one must end with the peer error at the deadline, and the fourth
#   goes on. Several calls then miss their own deadline on one connection,
#   which counts as one miss: the victim is taken back after 1 s, not later,
#   each time (it answers in between). In every round the QEMU log must name
#   one late call at least. Whether a second one reaches its own deadline
#   before the first one's drop ends it is a matter of microseconds, so there
#   are 3 to 10 rounds, until every VM had one with two; if one never had, the
#   case was not exercised, and the run fails for that.
#   Run: QNTB_OPTS_<last VM>=x-mute-calls=<abs path of out/share>/sync/mute
#        TEST_ARGS=mute scripts/run-fabric.sh <N> tests/f6-dma.sh
#
# The peer error is 4. A copy through the mapping (fast-mw) that is cut off in
# the middle may also say 3, "the window closed": the mapping goes before the
# link does.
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
wait_file() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ $i -gt $(($2 * 10)) ] && return 1; sleep 0.1; done; }
barrier() {
    touch "$SYNC/$ME.$1"
    for v in $ALL; do wait_file "$SYNC/$v.$1" 200 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}

ALL=$(cat $SHARE/fabric.txt)
MODE=$(cat $SHARE/test-args)
FAST=$(cat $SHARE/fast-mw)
N=0; P=-1; LAST=""
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); LAST=$v; done
NP=$((N - 1)); K=$((2 * NP)); FIRST=${ALL%% *}
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
me_at() { if [ "$P" -lt "$1" ]; then echo "$P"; else echo $((P - 1)); fi; }   # our pidx at port $1
DL=2500; READ_MAX=3000
log "fabric: $ME port $P of $N boot $BOOT, victim $LAST, ${MODE:-stop}, fast-mw $FAST"
[ $N -ge 3 ] && [ $N -le 4 ] || { fail "needs N = 3 or 4"; log "RESULT: $FAILS failures"; exit 0; }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"
L=/sys/kernel/debug/qntb_dmaload
cmd() { echo "$*" > $L/cmd || fail "qntb_dmaload: $*"; }
line() { grep "^$1 " $L/stat; }
# field <line> <name>: the word after <name>
field() { echo "$1" | awk -v n="$2" '{ for (i = 1; i < NF; i++) if ($i == n) { print $(i + 1); exit } }'; }
up_all() {
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "$1: peer$i link not up"
        i=$((i + 1))
    done
}
echo Y > $D/link
up_all start
i=0; while [ $i -lt $NP ]; do
    echo 1048576 > $D/peer$i/mw_trans$(me_at $(port_of $i)) || fail "peer$i mw_trans"
    i=$((i + 1))
done

MUTE_MIN=3 MUTE_MAX=10  # rounds
SZ=131072               # two chunks a copy on the message path
VI=$((NP - 1))          # the victim's pidx (it has the highest port) and low window
HI=$((K - 1 - VI))      # its high window, closed

# 50 copies there and back: <what> <pidx>
check_copy() {
    cmd start 0 $2 0 $SZ 50
    k=0; while line "ch 0" | grep -q " run " && [ $k -lt 100 ]; do k=$((k + 1)); sleep 0.1; done
    s=$(line "ch 0")
    case "$s" in
    *" done rounds 50 bad 0 "*) pass "$1: 50 copies to peer$2 and back, data correct" ;;
    *) fail "$1: copies to peer$2: $s" ;;
    esac
}
finish() {
    barrier done
    rmmod qntb_dmaload || fail "rmmod qntb_dmaload"
    i=0; while [ $i -lt $NP ]; do echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i)); i=$((i + 1)); done
    barrier closed
    echo N > $D/link
    rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
    log "RESULT: $FAILS failures"
    exit 0
}

# ---- the victim
if [ "$ME" = "$LAST" ]; then
    if [ "$MODE" = kill ]; then
        if [ "$BOOT" = 1 ]; then
            barrier up
            sleep 250                   # killed long before
            fail "$ME was not killed"
        fi
        touch $SYNC/$ME.back
        barrier checked
    else
        barrier up
        # mute: until the first VM says that it was the last round
        [ "$MODE" = mute ] && { r=mute1; go=unmuted; } || { r=engine; go=resumed; }
        while [ -n "$r" ]; do
            wait_file $SYNC/$go-$r 300 || fail "$r: never $go"
            up_all "$r: $go"
            barrier up-$r
            barrier checked-$r
            case $r in
            engine) r=reads ;;
            reads) r="" ;;
            *) wait_file $SYNC/after-$r 100 || fail "$r: no word on the next round"
               r=$(cat $SYNC/after-$r) ;;
            esac
        done
    fi
    i=0; while [ $i -lt $NP ]; do check_copy "victim" $i; i=$((i + 1)); done
    finish
fi
barrier up

# The channels: OTHERS copy to peers that keep running, VCH to the victim
start_load() {
    OTHERS=0; cmd start 0 0 0 $SZ 0
    if [ "$MODE" = kill ]; then
        VCH="1 2 3"
        for c in $VCH; do cmd start $c $VI $((c * 262144)) $SZ 0; done
    else
        OTHERS="0 1"; VCH=2
        if [ $NP = 3 ]; then cmd start 1 1 0 $SZ 0; else cmd start 1 0 262144 $SZ 0; fi
        cmd start 2 $VI 262144 $SZ 0
    fi
    sleep 1
    cmd mark
}
# Waits, without a BAR0 read, until the channels to the victim have ended
wait_ended() {
    k=0
    while for c in $VCH; do line "ch $c"; done | grep -q " run " && [ $k -lt 200 ]; do
        k=$((k + 1)); sleep 0.1
    done
    sleep 1
}
check_victim() {        # <what> <limit ms> [<least ms>]
    for c in $VCH; do
        s=$(line "ch $c"); e=$(field "$s" err); w=$(field "$s" waited)
        case "$s" in *" error "*) ok=1 ;; *) ok=0 ;; esac
        [ "$e" = 4 ] || { [ "$e" = 3 ] && [ "$FAST" = on ]; } || ok=0
        # the copy into the closed window is always a call
        [ $c = 3 ] && [ "$MODE" != kill ] && [ "$e" != 4 ] && ok=0
        [ $ok = 1 ] && [ "$w" -le $2 ] && [ "$w" -ge ${3:-0} ] && [ "$(field "$s" bad)" = 0 ] &&
            pass "$1: channel $c to the victim ended with error $e, $w ms after its last copy" ||
            fail "$1: channel $c to the victim, want the peer error after ${3:-0} to $2 ms: $s"
    done
}
check_others() {        # <what> <longest gap allowed, ms; 0: only log it>
    for c in $OTHERS; do
        s=$(line "ch $c"); g=$(($(field "$s" gap) / 1000)); n=$(field "$s" rounds)
        case "$s" in *" run "*) ;; *) fail "$1: channel $c to another peer ended: $s"; continue ;; esac
        [ "$(field "$s" bad)" = 0 ] || fail "$1: channel $c: wrong data: $s"
        if [ $2 = 0 ]; then
            log "INFO $1: channel $c to another peer: longest gap $g ms, $n rounds"
        elif [ $g -lt $2 ]; then
            pass "$1: channel $c to another peer never stood still: longest gap $g ms, $n rounds"
        else
            fail "$1: channel $c to another peer stood still for $g ms"
        fi
    done
}
stop_load() { for c in $OTHERS $VCH; do cmd stop $c; done; }
# <regex>: how many lines of this VM's log match (QEMU's lines are in it too)
count_log() {
    rm -f "$SYNC/${ME:?}.counted"
    echo "$1" > $SYNC/$ME.countre; mv $SYNC/$ME.countre $SYNC/$ME.count
    wait_file $SYNC/$ME.counted 30 && cat $SYNC/$ME.counted || echo 0
}
# <step>: the first VM waits until every VM but the victim is there
gather() {
    touch $SYNC/$ME.$1
    [ "$ME" = "$FIRST" ] || return 1
    for v in $ALL; do [ $v = $LAST ] || wait_file $SYNC/$v.$1 100 || fail "$1: $v is missing"; done
}

if [ "$MODE" = kill ]; then
    start_load
    gather loaded && touch $SYNC/$LAST.kill
    wait_ended
    check_victim kill 1000
    check_others kill 500
    stop_load
    if gather killseen; then
        wait_file $SYNC/$LAST.killed 30 || fail "kill: $LAST was not killed"
        touch $SYNC/$LAST.restart
    fi
    wait_file $SYNC/$LAST.back 100 || fail "kill: $LAST did not come back"
    up_all "kill: after the restart"
    barrier checked
    check_copy "kill: after the restart" $VI
    finish
fi

if [ "$MODE" = mute ]; then
    VPORT=$((N - 1)); VCH="1 2 3"; OTHERS=0
    seen=0; both=0; round=1
    while [ $round -gt 0 ]; do
        r=mute$round
        cmd start 0 0 0 $SZ 0
        sleep 0.5
        cmd mark
        cmd hold
        for c in $VCH; do cmd start $c $HI $((c * 65536)) 4096 1; done
        if gather loaded-$r; then touch $SYNC/mute $SYNC/muted-$r; fi
        wait_file $SYNC/muted-$r 100 || fail "$r: no mute"
        sleep 0.3
        cmd release
        wait_ended
        check_victim $r $((DL + 500)) $((DL - 100))
        check_others $r 500
        if gather measured-$r; then rm -f "${SYNC:?}/mute"; touch $SYNC/unmuted-$r; fi
        wait_file $SYNC/unmuted-$r 100 || fail "$r: the mute did not end"
        echo "$ME port $VPORT missed a call deadline, taken back in (1000|[0-9]{1,3}) ms" >> $SHARE/expect-log.txt
        up_all "$r: unmuted"
        stop_load
        barrier up-$r
        # with calls: the victim answers, so that its damping starts over
        [ "$(cat $D/peer$VI/spad0)" = 0xffffffff ] && fail "$r: the victim does not answer again"
        check_copy "$r: unmuted" $VI
        n=$(count_log "peer port $VPORT did not answer MW_WR within call-timeout-ms"); late=$((n - seen)); seen=$n
        [ $late -ge 1 ] && pass "$r: $late calls missed their own deadline" ||
            fail "$r: the log names no call that missed its own deadline"
        [ $late -ge 2 ] && { both=$((both + 1)); touch $SYNC/$ME.both; }
        barrier checked-$r
        # the first VM decides whether there is another round
        if [ "$ME" = "$FIRST" ]; then
            next=""
            for v in $ALL; do
                [ $v = $LAST ] || [ -e $SYNC/$v.both ] || [ $round -ge $MUTE_MAX ] || next=mute$((round + 1))
            done
            [ $round -lt $MUTE_MIN ] && next=mute$((round + 1))
            echo "$next" > $SYNC/after-$r.new; mv $SYNC/after-$r.new $SYNC/after-$r
        fi
        wait_file $SYNC/after-$r 100 || fail "$r: no word on the next round"
        next=$(cat $SYNC/after-$r)
        [ -n "$next" ] && round=${next#mute} || { rounds=$round; round=0; }
    done
    [ $both -ge 1 ] && pass "mute: two calls missed their own deadline in $both of $rounds rounds" ||
        fail "mute: not exercised: never two late calls in one of $rounds rounds"
    finish
fi

for r in engine reads; do
    start_load
    if gather loaded-$r; then
        # .paused of the round before
        rm -f "${SYNC:?}/${LAST:?}.paused" "${SYNC:?}/${LAST:?}.resumed"
        touch $SYNC/$LAST.stop
        wait_file $SYNC/$LAST.paused 60 || fail "$r: $LAST not stopped"
        touch $SYNC/paused-$r
    fi
    wait_file $SYNC/paused-$r 100 || fail "$r: $LAST not stopped"
    if [ $r = reads ]; then
        cmd reads 5000
        wait_ended
        check_victim $r $((2 * DL + 500))
        check_others $r 0
        s=$(line reads); w=$(field "$s" worst)
        [ $w -le $READ_MAX ] && [ $(field "$s" slow) -le 2 ] &&
            pass "reads: the longest BAR0 read took $w ms, $(field "$s" slow) over 200 ms" ||
            fail "reads: $s, want at most $READ_MAX ms and 2 slow ones"
    else
        cmd start 3 $HI 0 $SZ 1
        VCH="2 3"
        wait_ended
        check_victim $r $((DL + 500))
        check_others $r 500
    fi
    if gather measured-$r; then
        touch $SYNC/$LAST.cont
        wait_file $SYNC/$LAST.resumed 60 || fail "$r: $LAST not continued"
        touch $SYNC/resumed-$r
    fi
    wait_file $SYNC/resumed-$r 100 || fail "$r: $LAST not continued"
    up_all "$r: after SIGCONT"
    check_others "$r, up to the victim's return" 0
    stop_load
    barrier up-$r
    check_copy "$r: after SIGCONT" $VI
    barrier checked-$r
done
finish
