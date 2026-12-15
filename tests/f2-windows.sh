#!/bin/sh
# Fabric memory windows through ntb_tool, every ordered pair of ports (runs
# under scripts/run-fabric.sh). K = 2 (N - 1) outbound windows: low window
# o < N - 1 reaches pidx o, high window o >= N - 1 reaches pidx K - 1 - o,
# and lands at the target in slot (the sender's pidx there, o).
# - Counts: K outbound windows, K inbound slots for every peer.
# - Each VM opens (mw_trans) only the live low slot of every peer: the one
#   that peer's low window reaches it through. Every sender maps both its
#   windows to every peer (peer_mw_trans) and writes a pattern through
#   each; it reads the low one back through the window.
# - Each receiver finds the low pattern of every sender in that sender's
#   slot. The high slot was not open: the high write was dropped, and the
#   slot reads zero once it is opened.
# - Then the high slots: written, read back by the sender, found by the
#   receiver. A 256 KiB write through each high window is timed (direct
#   stores with fast-mw, a trap per store without).
# - Window DMA: a dmaengine client (tests/kmod/qntb_dmaclient) copies 4 KiB
#   through each window to every peer, then reads it back; the receiver
#   finds it in the slot.
# - N = 4: the BAR padding after the last window reads all ones.
# TEST_ARGS="<vm> replace": then the harness replaces that VM (not port 0)
# while every peer has its windows to it open and mapped. Its new boot
# opens its low slots again; every peer writes through its low window to
# it (a new session: new grants) and it writes back through its own low
# windows into the slots the peers still have open; both sides check.
ME="$1"
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
FAILS=0
BOOT=$(cat $SYNC/$ME.boot)
# a restarted VM keeps the lines (and failures) of its earlier boot
if [ "$BOOT" = 1 ]; then : > "$RES"; else FAILS=$(grep -c '^FAIL' "$RES"); fi
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }
wait_file() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ $i -gt $(($2 * 10)) ] && return 1; sleep 0.1; done; }
barrier() {
    touch "$SYNC/$ME.$1"
    for v in $ALL; do wait_file "$SYNC/$v.$1" 120 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}
now_ms() { bash -c 'echo $(( ${EPOCHREALTIME/./} / 1000 ))'; }

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); done
NP=$((N - 1)); K=$((2 * NP))
pidx_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 - 1)); fi; }
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
# our pidx at port $1
me_at() { if [ "$P" -lt "$1" ]; then echo "$P"; else echo $((P - 1)); fi; }
set -- $(cat $SHARE/test-args)
VICTIM=${1:-}; MODE=${2:-}
VP=-1; n=0; for v in $ALL; do [ "$v" = "$VICTIM" ] && VP=$n; n=$((n + 1)); done
log "fabric: $ME port $P of $N, K=$K, boot $BOOT${MODE:+, $MODE $VICTIM}"
# pattern <from port> <to port> <lo|hi>: 32 bytes
pat() { printf 'f2w %d->%d %s ......................' "$1" "$2" "$3" | cut -c1-32; }
rd() { dd if="$1" bs=32 count=1 2>/dev/null; }
pat2() { printf 'f2w-r %d->%d ......................' "$1" "$2" | cut -c1-32; }

# The replaced VM's new boot: open the low slots again and exchange data
if [ "$BOOT" != 1 ]; then
    modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
    D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
    echo Y > $D/link
    i=0; while [ $i -lt $NP ]; do
        timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "boot $BOOT: peer$i link not up"
        echo 65536 > $D/peer$i/mw_trans$(me_at $(port_of $i)) || fail "boot $BOOT: peer$i mw_trans"
        echo "0:65536" > $D/peer$i/peer_mw_trans$i || fail "boot $BOOT: peer$i peer_mw_trans$i"
        i=$((i + 1))
    done
    barrier rejoined
    barrier rsent
    i=0; while [ $i -lt $NP ]; do
        q=$(port_of $i); w=$(me_at $q); r=$(rd $D/peer$i/mw$w)
        [ "$r" = "$(pat2 $q $P)" ] && pass "boot $BOOT: port $q -> port $P through the new session" ||
            fail "boot $BOOT: port $q -> port $P: slot ($i,$w) holds '$r'"
        printf '%s' "$(pat2 $P $q)" > $D/peer$i/peer_mw$i || fail "boot $BOOT: write peer_mw$i"
        i=$((i + 1))
    done
    cat $D/db > /dev/null
    barrier rback
    barrier rdone
    i=0; while [ $i -lt $NP ]; do
        echo "0:0" > $D/peer$i/peer_mw_trans$i; echo 0 > $D/peer$i/mw_trans$(me_at $(port_of $i))
        i=$((i + 1))
    done
    rmmod ntb_tool && rmmod ntb_hw_qntb || fail "rmmod"
    log "RESULT: $FAILS failures"
    exit 0
fi

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)

# ---- counts
ok=1; i=0
while [ $i -lt $NP ]; do
    n=$(ls $D/peer$i | grep -c '^mw_trans'); m=$(ls $D/peer$i | grep -c '^peer_mw_trans')
    [ "$n" = $K ] && [ "$m" = $K ] || { ok=0; fail "peer$i: $n inbound, $m outbound windows, want $K"; }
    i=$((i + 1))
done
[ $ok = 1 ] && pass "$K inbound slots per peer, $K outbound windows"

echo Y > $D/link
i=0; while [ $i -lt $NP ]; do
    timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i link not up"
    i=$((i + 1))
done
barrier up


# ---- open the live low slot of every peer (64 KiB)
i=0; while [ $i -lt $NP ]; do
    w=$(me_at $(port_of $i))
    echo 65536 > $D/peer$i/mw_trans$w || fail "peer$i mw_trans$w"
    i=$((i + 1))
done
barrier lowopen

# ---- send: both windows to every peer
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); lo=$i; hi=$((K - 1 - i))
    echo "0:65536" > $D/peer$i/peer_mw_trans$lo || fail "peer$i peer_mw_trans$lo"
    echo "0:1048576" > $D/peer$i/peer_mw_trans$hi || fail "peer$i peer_mw_trans$hi"
    printf '%s' "$(pat $P $q lo)" > $D/peer$i/peer_mw$lo || fail "write peer_mw$lo"
    printf '%s' "$(pat $P $q hi)" > $D/peer$i/peer_mw$hi || fail "write peer_mw$hi"
    r=$(rd $D/peer$i/peer_mw$lo)
    [ "$r" = "$(pat $P $q lo)" ] && pass "port $P -> port $q: low window $lo read back" ||
        fail "port $P -> port $q: low window $lo read back '$r'"
    i=$((i + 1))
done
cat $D/db > /dev/null           # a BAR0 read: posted writes are applied
barrier sentlow

# ---- receive: the low pattern is there, the high write was dropped
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); w=$(me_at $q); hw=$((K - 1 - w))
    r=$(rd $D/peer$i/mw$w)
    [ "$r" = "$(pat $q $P lo)" ] && pass "port $q -> port $P: slot ($i,$w) holds the low pattern" ||
        fail "port $q -> port $P: slot ($i,$w) holds '$r'"
    echo 1048576 > $D/peer$i/mw_trans$hw || fail "peer$i mw_trans$hw"
    r=$(rd $D/peer$i/mw$hw | od -An -v -tx1 | tr -d ' \n')
    [ "$r" = "$(printf '%064d' 0)" ] && pass "port $q -> port $P: high write to the closed slot ($i,$hw) dropped" ||
        fail "port $q -> port $P: closed slot ($i,$hw) got '$r'"
    i=$((i + 1))
done
barrier highopen

# ---- the high windows
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); hi=$((K - 1 - i))
    printf '%s' "$(pat $P $q hi)" > $D/peer$i/peer_mw$hi || fail "write peer_mw$hi"
    r=$(rd $D/peer$i/peer_mw$hi)
    [ "$r" = "$(pat $P $q hi)" ] && pass "port $P -> port $q: high window $hi read back" ||
        fail "port $P -> port $q: high window $hi read back '$r'"
    t0=$(now_ms)
    dd if=/dev/zero of=$D/peer$i/peer_mw$hi bs=65536 count=4 seek=0 2>/dev/null ||
        fail "256 KiB through peer_mw$hi"
    t1=$(now_ms)
    log "INFO port $P -> port $q: 256 KiB through high window $hi in $((t1 - t0)) ms"
    printf '%s' "$(pat $P $q hi)" > $D/peer$i/peer_mw$hi
    i=$((i + 1))
done
cat $D/db > /dev/null
barrier senthigh
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); hw=$((K - 1 - $(me_at $q)))
    r=$(rd $D/peer$i/mw$hw)
    [ "$r" = "$(pat $q $P hi)" ] && pass "port $q -> port $P: slot ($i,$hw) holds the high pattern" ||
        fail "port $q -> port $P: slot ($i,$hw) holds '$r'"
    i=$((i + 1))
done

# ---- window DMA, 4 KiB at offset 4 KiB of each window
DEV=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
c=1; while [ $c -lt $NP ]; do c=$((c * 2)); done
barlen() { l=$(sed -n "$(($1 + 1))p" $DEV/resource); echo $(( $(echo $l | cut -d' ' -f2) - $(echo $l | cut -d' ' -f1) + 1 )); }
WS2=$(($(barlen 2) / c)); WS4=$(($(barlen 4) / c))
dmapat() { echo $((0x40 + 2 * $1 + $2)); }     # <from port> <0 low, 1 high>
dmaclient() {   # <step> <o> <pattern>: one dmaengine copy, PASS/FAIL from dmesg
    if [ $2 -lt $NP ]; then b=2; off=$(($2 * WS2 + 4096)); else b=4; off=$((($2 - NP) * WS4 + 4096)); fi
    insmod $SHARE/qntb_dmaclient.ko dev=$(basename $DEV) step=$1 bar=$b off=$off pattern=$3 &&
        rmmod qntb_dmaclient || return 1
    dmesg | grep 'qntb_dmaclient: SUMMARY' | tail -n 1 | grep -q '1 passed, 0 failed'
}
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i)
    for o in $i $((K - 1 - i)); do
        kind=$([ $o -lt $NP ] && echo 0 || echo 1)
        dmaclient good $o $(dmapat $P $kind) && dmaclient read $o $(dmapat $P $kind) &&
            pass "port $P -> port $q: DMA through window $o, written and read back" ||
            fail "port $P -> port $q: DMA through window $o: $(dmesg | grep 'qntb_dmaclient: FAIL' | tail -n 2 | tr '\n' ' ')"
    done
    i=$((i + 1))
done
barrier dma
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); w=$(me_at $q)
    for x in $w $((K - 1 - w)); do
        kind=$([ $x -lt $NP ] && echo 0 || echo 1)
        want=$(printf %02x $(dmapat $q $kind))
        r=$(dd if=$D/peer$i/mw$x bs=4096 skip=1 count=1 2>/dev/null | od -An -v -tx1 | tr -s ' \n' '\n' | grep -v '^$' | sort -u | tr '\n' ' ')
        [ "$r" = "$want " ] && pass "port $q -> port $P: slot ($i,$x) holds the DMA data" ||
            fail "port $q -> port $P: slot ($i,$x) DMA bytes '$r', want $want"
    done
    i=$((i + 1))
done

# ---- BAR padding (N - 1 not a power of two): reads all ones
if [ $((NP & (NP - 1))) != 0 ] && command -v devmem > /dev/null; then
    dev=$(ls -d /sys/bus/pci/drivers/ntb_hw_qntb/0000:* | head -n 1)
    for bar in 2 4; do
        line=$(sed -n "$((bar + 1))p" $dev/resource)
        start=$(($(echo $line | cut -d' ' -f1))); end=$(($(echo $line | cut -d' ' -f2)))
        size=$(( (end - start + 1) ))
        # the BAR is NP windows rounded up to a power of two
        c=1; while [ $c -lt $NP ]; do c=$((c * 2)); done
        ws=$((size / c)); pad=$((start + NP * ws))
        r=$(devmem $pad 32 2>/dev/null)
        case "$r" in
        0xFFFFFFFF|0xffffffff) pass "BAR$bar padding at +$(printf %#x $((NP * ws))) reads all ones" ;;
        "") log "INFO BAR$bar padding: devmem not allowed" ;;
        *) fail "BAR$bar padding reads $r" ;;
        esac
    done
fi
if [ "$MODE" = replace ]; then
    if [ "$ME" = "$VICTIM" ]; then
        touch $SYNC/$ME.replace
        sleep 600                   # the harness stops and kills this QEMU
        exit 0
    fi
    VI=$(pidx_of $VP)
    timeout 90 sh -c "echo N > $D/peer$VI/link_event" && pass "peer$VI ($VICTIM) went down (replaced)" ||
        fail "peer$VI ($VICTIM) did not go down"
    timeout 120 sh -c "echo Y > $D/peer$VI/link_event" && pass "peer$VI ($VICTIM) up again" ||
        fail "peer$VI ($VICTIM) did not come back"
    barrier rejoined
    # our windows to it are still mapped by ntb_tool; the device needs
    # new grants from the new session
    printf '%s' "$(pat2 $P $VP)" > $D/peer$VI/peer_mw$VI || fail "write peer_mw$VI"
    r=$(rd $D/peer$VI/peer_mw$VI)
    [ "$r" = "$(pat2 $P $VP)" ] && pass "port $P -> port $VP: low window read back after the replace" ||
        fail "port $P -> port $VP: low window read back '$r' after the replace"
    cat $D/db > /dev/null
    barrier rsent
    barrier rback
    w=$(me_at $VP); r=$(rd $D/peer$VI/mw$w)
    [ "$r" = "$(pat2 $VP $P)" ] && pass "port $VP -> port $P: slot ($VI,$w) holds the new session's data" ||
        fail "port $VP -> port $P: slot ($VI,$w) holds '$r'"
    barrier rdone
else
    barrier done
fi

# Close the windows first: the kernel's ntb_tool oopses when it is removed
# with outbound windows mapped (tool_clear_mws, see tests/p5-ntb_tool-uaf.sh).
i=0; while [ $i -lt $NP ]; do
    for o in $i $((K - 1 - i)); do echo "0:0" > $D/peer$i/peer_mw_trans$o; done
    w=$(me_at $(port_of $i))
    for x in $w $((K - 1 - w)); do echo 0 > $D/peer$i/mw_trans$x; done
    i=$((i + 1))
done
rmmod ntb_tool && rmmod ntb_hw_qntb || fail "rmmod"
[ $FAILS = 0 ] && pass "modules removed"
log "RESULT: $FAILS failures"
