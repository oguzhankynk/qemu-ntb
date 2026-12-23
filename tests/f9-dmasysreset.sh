#!/bin/sh
# The whole VM is reset (QMP system_reset) while the DMA channels of its
# device copy (runs under scripts/run-fabric.sh with QMP=1, N = 2 or 3, or
# N = 2 with TWO_NODE=1; needs tests/kmod built). VM a is reset 3 times.
# TEST_ARGS: healthy (default): all channels copy from the peers. stall: the
#   last VM is stopped (SIGSTOP) first, one channel waits for it in a call;
#   it goes on right after the reset.
# Required: from the end of the reset on, scripts/qmp-request.py sees no write
# to the buffers of the copies for 1 s (it looks at the guest's RAM from the
# host, with the VM stopped, so the next boot can't write there); the reset
# takes at most (stopped peers + 1) deadlines + 0.5 s (only logged without a
# deadline); after the boot DMA to every peer works on every channel, with a
# data check.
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
MODE=$(cat $SHARE/test-args); MODE=${MODE:-healthy}
ROUNDS=3
log "$LINK: $ME port $P of $N boot $BOOT, $MODE, fast-mw $FAST, deadline $DL ms, copies of $LEN bytes"
STALLED=0; [ "$MODE" = stall ] && STALLED=1

load_driver
up_all start
windows
insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"

if [ "$ME" != "$FIRST" ]; then
    r=1; while [ $r -le $ROUNDS ]; do
        barrier up-$r
        barrier copied-$r
        timeout 100 sh -c "echo N > $D/peer0/link_event" && pass "round $r: the link to $FIRST went down" ||
            fail "round $r: the link to $FIRST is still up"
        up_all "round $r"
        r=$((r + 1))
    done
    barrier up-$r
    barrier copied-$r
else
    if [ $BOOT -gt 1 ]; then
        r=$((BOOT - 1))
        wait_file $SYNC/$ME.sysreset-done 20 || fail "round $r: no answer about the reset"
        q=$(cat $SYNC/$ME.sysreset-done)
        mv $SYNC/$ME.sysreset-done $SYNC/$ME.reset-seen
        log "INFO round $r, host: $q"
        case "$q" in *error*|"") fail "round $r: QMP: $q" ;; esac
        ok $([ "$(field "$q" late)" = 0 ] && [ "$(field "$q" used)" -ge 4 ]; echo $?) \
            "round $r: nothing written after the reset ($(field "$q" used) of $(field "$q" pages) pages had been written by copies)"
        t=$(echo "$q" | awk '{ print $2 }'); lim=$(((STALLED + 1) * DL + 500))
        if [ $DL = 0 ]; then log "INFO round $r: no deadline, reset took $t ms"
        else ok $([ "$t" -le $lim ]; echo $?) "round $r: the reset took $t ms (limit $lim)"; fi
        if [ $STALLED = 1 ]; then
            ok $([ "$(field "$q" resumed)" = 1 ]; echo $?) "round $r: $LAST went on meanwhile"
            rm -f "${SYNC:?}/${LAST:?}.paused" "${SYNC:?}/${LAST:?}.resumed"
        fi
    fi
    barrier up-$BOOT
    check_copies "boot $BOOT"
    barrier copied-$BOOT
    if [ $BOOT -le $ROUNDS ]; then
        VI=$((NP - 1)); HI=$((2 * NP - 1 - VI))     # the last VM: its low window, its high one (closed)
        for c in 0 1 2 3; do
            o=$((c % NP)); [ $STALLED = 1 ] && o=$VI
            cmd fill $c $o $((c * LEN)) $LEN
            [ $STALLED = 1 ] && [ $c = 3 ] || cmd flood $c $o $((c * LEN)) $LEN
        done
        sleep 0.5
        arg=""
        if [ $STALLED = 1 ]; then
            touch $SYNC/$LAST.stop
            wait_file $SYNC/$LAST.paused 60 || fail "$LAST not stopped"
            cmd flood 3 $HI 0 65536
            sleep 0.1
            arg=" cont=$LAST"
        fi
        n=$(grep -c '^ch .* run ' $L/stat)
        ok $([ $n = 4 ]; echo $?) "boot $BOOT: 4 channels busy before the reset ($n)"
        b=$(awk '$1 == "buf" { printf "%s%s:%s", s, $3, $4; s = "," }' $L/stat)
        echo "buf=$b$arg" > $SYNC/reset.tmp; mv $SYNC/reset.tmp $SYNC/$ME.sysreset
        sleep 100
        fail "boot $BOOT: no reset within 100 s"
    fi
fi
rmmod qntb_dmaload || fail "rmmod qntb_dmaload"
i=0; while [ $i -lt $NP ]; do echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i)); i=$((i + 1)); done
barrier closed
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
