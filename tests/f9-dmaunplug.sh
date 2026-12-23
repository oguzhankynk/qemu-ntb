#!/bin/sh
# The device is unplugged (QMP device_del) while its DMA channels copy (runs
# under scripts/run-fabric.sh with QMP=1 ROOT_PORT=1, N = 2 or 3, or N = 2 with
# TWO_NODE=1; needs tests/kmod built). VM a loses its device; it powers the
# slot off itself, with the channels running: a guest that does not quiesce
# the device first.
# TEST_ARGS: healthy (default): all four channels copy from the peers, and the
#   peers copy from a. stall: the last VM is stopped (SIGSTOP) first; one
#   channel then waits for it in a call, also with fast-mw.
# Required: QEMU lives on; the removal itself (the guest's config write that
# powers the slot off, the BQL is held) takes at most 1 s, stopped peer or not;
# device_del to DEVICE_DELETED at most (stopped peers + 1) deadlines + 1 s; the
# running peers see the link go down within 1 s of it, the stopped one after
# SIGCONT; a's memory is not written any more afterwards.
# TEST_ARGS="<mode> busy": the guest's other CPUs keep queueing copies, so they
# write to the device's registers while the device goes; without, the copies
# queued before are in progress, and nobody touches a register.
# TEST_ARGS="<mode> busy <what>": the other CPUs also access the device without
# a pause until 200 ms after the removal. bar0r, bar0w: a register; mwr, mww:
# the first memory window. A CPU that found the region in the memory map just
# before the removal does its access just after it, so these runs must leave
# QEMU alive. (msixr and msixw, the MSI-X table, exist too, but with QEMU 11.1
# they end QEMU: hw/pci/msix.c handles such an access to a freed table, for
# every PCI device.) More CPUs (SMP=4) hit the moment more often. Commas may
# stand for the spaces.
# In two-node mode with call-timeout-ms=0 (the default there) the times are
# only logged.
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
read -r MODE BUSY HAMMER <<EOF
$(tr , ' ' < $SHARE/test-args)
EOF
MODE=${MODE:-healthy}
[ "$BUSY" = busy ] && QUIET=0 || QUIET=1
log "$LINK: $ME port $P of $N, $MODE $BUSY $HAMMER, fast-mw $FAST, deadline $DL ms, copies of $LEN bytes"
STALLED=0; RUNNING=""
[ "$MODE" = stall ] && STALLED=1
for v in $ALL; do
    [ $v = $FIRST ] && continue
    [ $STALLED = 1 ] && [ $v = $LAST ] && continue
    RUNNING="$RUNNING${RUNNING:+,}$v"
done

load_driver
up_all start
windows
insmod $SHARE/qntb_dmaload.ko dev=$(basename $DEV) || fail "qntb_dmaload"
barrier up

if [ "$ME" != "$FIRST" ]; then
    # a is peer 0 of everybody
    cmd fill 0 0 0 $LEN && cmd flood 0 0 0 $LEN
    barrier flooding
    timeout 100 sh -c "echo N > $D/peer0/link_event" && touch $SYNC/$ME.down || fail "the link to $FIRST is still up"
    sleep 1
    s=$(line "ch 0"); e=$(field "$s" err)
    case "$s" in *" error "*) r=0 ;; *) r=1 ;; esac
    [ "$e" = 4 ] || { [ "$e" = 3 ] && [ "$FAST" = on ]; } || r=1
    ok $r "the copy from $FIRST ended with an error: $s"
    barrier checked
    rmmod qntb_dmaload || fail "rmmod qntb_dmaload"
    i=0; while [ $i -lt $NP ]; do echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i)); i=$((i + 1)); done
    echo N > $D/link
    rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
    log "RESULT: $FAILS failures"
    exit 0
fi

VI=$((NP - 1)); HI=$((2 * NP - 1 - VI))     # the last VM: its low window, its high one (closed)
for c in 0 1 2 3; do
    o=$((c % NP)); [ $STALLED = 1 ] && [ $c -ge 2 ] && o=$VI
    cmd fill $c $o $((c * LEN)) $LEN
    [ $STALLED = 1 ] && [ $c = 3 ] || cmd flood $c $o $((c * LEN)) $LEN
done
barrier flooding
sleep 1
if [ $STALLED = 1 ]; then
    touch $SYNC/$LAST.stop
    wait_file $SYNC/$LAST.paused 60 || fail "$LAST not stopped"
    cmd flood 3 $HI 0 65536
    sleep 0.2
fi
for c in 0 1 2 3; do line "ch $c"; done > /tmp/before
n=$(grep -c ' run ' /tmp/before)
ok $([ $n = 4 ]; echo $?) "4 channels busy before the removal ($n): $(awk '{ printf "%s ", $7 }' /tmp/before)copies"
echo "peers=$RUNNING" > $SYNC/unplug.tmp; mv $SYNC/unplug.tmp $SYNC/$ME.unplug
cmd eject 30000 $QUIET $HAMMER
wait_file $SYNC/$ME.unplugged 100 || fail "no answer about the removal"
q=$(cat $SYNC/$ME.unplugged); e=$(line eject)
log "INFO host: $q"
log "INFO guest: $e"
case "$q" in *error*|"") fail "QMP: $q" ;; esac
[ "$(field "$e" button)" = 1 ] && [ "$(field "$e" gone)" = 1 ]
ok $? "the slot was powered off on request and the device is gone"
[ -z "$HAMMER" ] || ok $([ "$(field "$e" hammered)" -gt 1000 ]; echo $?) "$(field "$e" hammered) other accesses ($HAMMER) before, during and after the removal"
ok $([ "$(field "$e" busy)" = 4 ]; echo $?) "$(field "$e" busy) channels had copies queued when the device went"
ok $([ "$(field "$e" late)" = 0 ]; echo $?) "nothing written in the 200 ms after the removal"
us=${e#eject }; us=${us%% *}
del=$(echo "$q" | awk '{ print $2 }'); lim=$(((STALLED + 1) * DL + 1000))
if [ $DL = 0 ]; then
    log "INFO no deadline: removal $us us, device_del to DEVICE_DELETED $del ms"
else
    ok $([ "$us" -le 1000000 ]; echo $?) "the removal took $us us (limit 1 s)"
    ok $([ "$del" -le $lim ]; echo $?) "device_del to DEVICE_DELETED: $del ms (limit $lim)"
fi
for v in $(echo $RUNNING | tr , ' '); do
    d=$(field "$q" down_${v}_ms)
    ok $([ "${d:--1}" -ge 0 ] && [ "$d" -le 1000 ]; echo $?) "$v saw the link go down $d ms after the removal"
done
if [ $STALLED = 1 ]; then
    cmd paint
    touch $SYNC/$LAST.cont
    wait_file $SYNC/$LAST.down 20
    ok $? "$LAST saw the link go down after SIGCONT"
    sleep 0.5
    cmd check; s=$(line changed)
    ok $([ "$s" = "changed 0" ]; echo $?) "nothing written after $LAST went on ($s)"
fi
barrier checked
# The device is gone for good, so the modules stay. But end their threads: one
# that wakes up while the kernel powers off can give a scheduler warning. (The
# command says EIO: the module misses the device.)
for c in 0 1 2 3; do echo stop $c > $L/cmd; done 2>/dev/null
log "RESULT: $FAILS failures"
