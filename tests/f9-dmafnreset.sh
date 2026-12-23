#!/bin/sh
# A function reset in the middle of copies on all DMA channels (runs under
# scripts/run-fabric.sh with ROOT_PORT=1, N = 2 or 3, or N = 2 with TWO_NODE=1;
# needs tests/kmod built). VM a resets its device through the RESET register
# and through a secondary bus reset of its root port (the device has no FLR),
# until 100 (600 without fast-mw) and 240 copies were cut off. Each of the two
# parts ends after 90 s at the latest, and fails if it cut off fewer by then.
# Required: once the BAR0 read after RESET, or the config write of the bus
# reset, has returned, nothing is written any more; after every reset a copy
# works again; at the end, with the driver loaded again, DMA to every peer
# works on every channel, with a data check.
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
    for v in $ALL; do wait_file "$SYNC/$v.$1" 280 || { fail "barrier $1 timed out ($v)"; return 1; }; done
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
log "$LINK: $ME port $P of $N, fast-mw $FAST, deadline $DL ms, copies of $LEN bytes"
load_driver
up_all start
windows
barrier up
if [ "$ME" = "$FIRST" ]; then
    insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"
    # progress on the console: a slow run and a stuck one look alike otherwise
    (while sleep 10; do echo "[$ME] progress: $(line fnreset)"; done) &
    PROG=$!
    for k in reg bus; do
        n=240
        [ $k = reg ] && { [ $FAST = off ] && n=600 || n=100; }
        cmd fnreset $k 0 0 $LEN $n
        s=$(line fnreset); cut=$(field "$s" cut)
        if [ "$cut" -ge $n ]; then pass "$k: $cut copies cut off: $s"
        else fail "$k: too few copies cut off, $cut of $n: $s"; fi
        ok $([ "$(field "$s" fail)" = 0 ]; echo $?) "$k: rounds without a working copy after the reset: $(field "$s" fail)"
        ok $([ "$(field "$s" late)" = 0 ]; echo $?) "$k: copies written after the reset: $(field "$s" late)"
        ok $([ "$(field "$s" wrong)" = 0 ]; echo $?) "$k: copies with wrong data after a reset: $(field "$s" wrong)"
    done
    kill $PROG
    # ntb_tool must not be removed with a window set (docs/UPSTREAM-NOTES.md, section 2)
    i=0; while [ $i -lt $NP ]; do echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i)); i=$((i + 1)); done
    rmmod qntb_dmaload && rmmod ntb_tool && rmmod ntb_hw_qntb || fail "rmmod after the resets"
    load_driver
fi
barrier reset
sleep 1
up_all "after the resets"
if [ "$ME" = "$FIRST" ]; then
    windows
    insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"
fi
barrier again
[ "$ME" = "$FIRST" ] && { check_copies "after the resets"; rmmod qntb_dmaload || fail "rmmod qntb_dmaload"; }
barrier copied
i=0; while [ $i -lt $NP ]; do echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i)); i=$((i + 1)); done
barrier closed
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
