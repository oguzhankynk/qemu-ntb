#!/bin/sh
# What the stock ntb_transport and ntb_netdev do on a fabric (runs under
# scripts/run-fabric.sh, N = 2 to 4). They are made for one peer:
# ntb_transport only warns about a device with more, uses peer index 0, and
# takes the link for up if ntb_link_is_up(), a mask of peers, is exactly 1.
# - N = 2: one peer, so it must work: carrier, ping both ways, 4 MiB with
#   tcpblast, intact.
# - N >= 3: nothing is expected to work, and what happens is only recorded
#   (INFO lines): first with only two ports up (every VM but the first and
#   one other, PARTNER, leaves ntb_hw_qntb unloaded), then after the others
#   have joined, then after they have left again. TEST_ARGS: PARTNER, default
#   b (the two see each other as peer 0; with c the first VM sees peer 1).
# Removing ntb_transport can use its context after it was freed: the link
# event of its own ntb_link_disable() queues the cleanup work again after that
# was cancelled (docs/UPSTREAM-NOTES.md, section 4). So the run fails now and
# then, with ntb_transport_link_cleanup or the workqueue in the report: often
# with a KASAN guest, seldom (an oops) with a normal one. That is the kernel's
# bug, not the device's. Such a run fails all the same: the harness then also
# names the bug (out/share/known-bugs.txt), but no report is waved through.
# It fails only if a module does not load or unload, if the links do not come
# up, or (N = 2) if the network does not work. The harness fails the run on a
# kernel BUG, WARNING, Oops or KASAN report.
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
PARTNER=$(cat $SHARE/test-args); PARTNER=${PARTNER:-b}
N=0; P=-1
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); done
NP=$((N - 1)); FIRST=${ALL%% *}
EARLY=0; { [ "$ME" = "$FIRST" ] || [ "$ME" = "$PARTNER" ]; } && EARLY=1
case "$ME" in "$FIRST") OTHER=$PARTNER ;; *) OTHER=$FIRST ;; esac
ip_of() { n=1; for v in $ALL; do [ "$v" = "$1" ] && echo 10.99.0.$n; n=$((n + 1)); done; }
log "fabric: $ME port $P of $N, first pair $FIRST and $PARTNER"
# known-bugs.txt: the cleanup work runs, or ran with ntb_transport unloaded; or
# the workqueue code uses the work after the module's context was freed. Never
# with a function of our driver where it happened or where the memory was
# freed, or no stack to tell by.
KNOWN='(Workqueue:|stack:)[^;]* ntb_transport_link_cleanup'
KNOWN="$KNOWN|last unloaded: ntb_transport[^;]*;[^;]*Workqueue: [a-z_]+ 0xffffffff"
KNOWN="$KNOWN|use-after-free in (assign_work|process_one_work|worker_thread|__mutex_[a-z_]+)\\+.* freed:[^;]* ntb_remove"
[ "$ME" = "$FIRST" ] && printf '%s\t%s\t%s\n' "$KNOWN" '(stack|maybe|freed):[^;]* _*qntb_|stack: ;' \
    'the ntb_transport use-after-free at rmmod: its link cleanup work is queued again after it was cancelled (docs/UPSTREAM-NOTES.md, section 4; fixed by the v4 teardown series)' \
    > $SHARE/known-bugs.txt

bits() { m=$(($1)); n=0; while [ $m != 0 ]; do n=$((n + (m & 1))); m=$((m >> 1)); done; echo $n; }
reg() { bar0=$(($(sed -n 1p $DEV/resource | cut -d' ' -f1))); devmem $((bar0 + $1)) 32; }
load() {
    ls /sys/class/net > /tmp/net.before
    modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_transport && modprobe ntb_netdev ||
        fail "loading modules"
    DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
    sleep 1
    IF=$(ls /sys/class/net | grep -vxF -f /tmp/net.before | head -n 1)
    [ -n "$IF" ] && pass "ntb_netdev interface $IF" || fail "no ntb_netdev interface"
    ip addr add $(ip_of $ME)/24 dev $IF && ip link set $IF up
}
unload() {
    ip link set $IF down
    rmmod ntb_netdev && rmmod ntb_transport && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
}
wait_peers() {          # <number of peers whose link must be up>
    k=0; while [ "$(bits $(reg 0x810))" != $1 ] && [ $k -lt 300 ]; do k=$((k + 1)); sleep 0.1; done
    [ $k -lt 300 ] || fail "up mask $(reg 0x810), want $1 peers"
}
carrier() { cat /sys/class/net/$IF/carrier 2>/dev/null; }
wait_carrier() { k=0; while [ "$(carrier)" != 1 ] && [ $k -lt $(($1 * 10)) ]; do k=$((k + 1)); sleep 0.1; done; [ "$(carrier)" = 1 ]; }
state() {               # <when>: what this VM sees
    wait_carrier 10
    barrier "$2-ready"
    r=no; ping -c 3 -W 2 $(ip_of $OTHER) > /tmp/ping.out 2>&1 && r=yes
    log "INFO $1: up mask $(reg 0x810), carrier $(carrier), ping $OTHER: $r"
    barrier "$2-pinged"
}

if [ $N = 2 ]; then
    load
    wait_peers 1
    wait_carrier 30 && pass "carrier up" || fail "carrier down"
    barrier up
    ping -c 5 -W 2 $(ip_of $OTHER) > /tmp/ping.out 2>&1 && pass "ping $OTHER: $(tail -n 1 /tmp/ping.out)" || fail "ping $OTHER"
    barrier pinged
    if [ $P = 1 ]; then
        $SHARE/tcpblast -l 5000 > /tmp/recv.txt 2>&1 &
        B=$!; barrier listen; wait $B; cp /tmp/recv.txt $SHARE/recv.txt
    else
        barrier listen; sleep 0.5
        $SHARE/tcpblast $(ip_of $OTHER) 5000 4 > /tmp/send.txt 2>&1 || fail "tcpblast"
    fi
    barrier sent
    if [ $P = 0 ]; then
        s=$(sed -n 's/.*bytes=\([0-9]*\).*fnv=\([0-9a-f]*\).*/\1 \2/p' /tmp/send.txt)
        r=$(sed -n 's/.*bytes=\([0-9]*\).*fnv=\([0-9a-f]*\).*/\1 \2/p' $SHARE/recv.txt)
        [ -n "$s" ] && [ "$s" = "$r" ] && pass "4 MiB intact ($s)" || fail "sent '$s', received '$r'"
    fi
else
    [ $EARLY = 1 ] && load
    barrier early
    if [ $EARLY = 1 ]; then
        wait_peers 1
        state "two ports up" two
    else
        barrier two-ready; barrier two-pinged
        load
    fi
    barrier joined
    wait_peers $NP
    sleep 3
    state "all $N ports up" all
    [ $EARLY = 1 ] || unload
    barrier left
    if [ $EARLY = 1 ]; then
        wait_peers 1
        state "two ports up again" again
    else
        barrier again-ready; barrier again-pinged
    fi
fi
if [ $N = 2 ] || [ $EARLY = 1 ]; then
    dmesg | grep -E 'ntb_transport|ntb_netdev|Multi-port|qp [0-9]+:|QP' | sed 's/^\[[^]]*\] *//' |
        sort | uniq -c | while read -r l; do log "INFO dmesg: $l"; done
    unload
fi
barrier done
log "RESULT: $FAILS failures"
