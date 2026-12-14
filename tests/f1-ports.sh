#!/bin/sh
# Fabric ports and per-peer link (runs under scripts/run-fabric.sh).
# Each VM loads ntb_hw_qntb and ntb_tool and checks through ntb_tool's
# debugfs files: its own port, the peers' ports in pidx order (the other
# ports, ascending), all peer links down before link enable and up after.
# Then one VM (TEST_ARGS, default b) is killed and started again: on every
# other VM only that peer's link goes down and comes back, the other peers
# stay up the whole time, and the restarted VM sees all peers up again.
# TEST_ARGS="<vm> replace": the harness stops that VM's QEMU and starts it
# again while the others still hold its old connections, so a new HELLO
# replaces a live connection. TEST_ARGS="<vm> cycle": before the VM comes
# up again, the harness kills it several times right after its device
# connects (run-fabric.sh, KILL_DELAYS).
ME="$1"
SHARE=/mnt/share
SYNC=$SHARE/sync
RES=$SHARE/result-$ME.txt
FAILS=0
log()  { echo "[$ME] $*"; echo "$*" >> "$RES"; }
pass() { log "PASS $*"; }
fail() { log "FAIL $*"; FAILS=$((FAILS + 1)); }
wait_file() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ $i -gt $(($2 * 10)) ] && return 1; sleep 0.1; done; }
barrier() {
    touch "$SYNC/$ME.$1"
    for v in $ALL; do wait_file "$SYNC/$v.$1" 120 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}

ALL=$(cat $SHARE/fabric.txt)
# TEST_ARGS: "<victim> [flap|replace|cycle]". flap: run with QNTB_OPTS=drop-link-down=on,
# so the device raises no event for the down; the driver must then report
# the down itself when the up event comes (dmesg "link down and up").
read -r VICTIM MODE < $SHARE/test-args; VICTIM=${VICTIM:-b}
BOOT=$(cat $SYNC/$ME.boot)
N=0; P=-1; VP=-1
for v in $ALL; do
    [ "$v" = "$ME" ] && P=$N
    [ "$v" = "$VICTIM" ] && VP=$N
    N=$((N + 1))
done
NP=$((N - 1))
pidx_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 - 1)); fi; }
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
# The first VM that is not the victim lets the harness restart it.
COORD=""
for v in $ALL; do [ "$v" != "$VICTIM" ] && [ -z "$COORD" ] && COORD=$v; done

# A restarted VM keeps the lines (and failures) of its earlier boots
if [ "$BOOT" = 1 ]; then : > "$RES"; else FAILS=$(grep -c '^FAIL' "$RES"); fi
log "fabric: $ME port $P of $N, boot $BOOT, victim $VICTIM (port $VP)"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
dmesg | grep -q "fabric port $P of $N:" && pass "probe: fabric port $P of $N" ||
    fail "probe line: $(dmesg | grep ntb_hw_qntb | tail -n 3)"
DIRS=$(ls -d /sys/kernel/debug/ntb_tool/* 2>/dev/null)
[ "$(echo $DIRS | wc -w)" = 1 ] && pass "one NTB device" || fail "NTB devices: $DIRS"
D=$(echo $DIRS | cut -d' ' -f1)

# Ports: own port, and the peers' ports dense and ascending in pidx order
[ "$(cat $D/port)" = "$P" ] && pass "port $P" || fail "port: $(cat $D/port), want $P"
n=$(ls -d $D/peer[0-9]* | wc -l)
[ "$n" = "$NP" ] && pass "$NP peers" || fail "$n peers, want $NP"
ports=""; want=""
i=0; while [ $i -lt $NP ]; do
    ports="$ports $(cat $D/peer$i/port)"; want="$want $(port_of $i)"; i=$((i + 1))
done
[ "$ports" = "$want" ] && pass "peer ports in pidx order:$ports" || fail "peer ports:$ports, want$want"

links() { s=""; i=0; while [ $i -lt $NP ]; do read -r l < $D/peer$i/link; s="$s$l"; i=$((i + 1)); done; echo "$s"; }
ALLN=$(i=0; while [ $i -lt $NP ]; do printf N; i=$((i + 1)); done)
ALLY=$(i=0; while [ $i -lt $NP ]; do printf Y; i=$((i + 1)); done)
[ "$(links)" = "$ALLN" ] && pass "all links down before link enable" || fail "links before enable: $(links)"

[ "$BOOT" = 1 ] && barrier loaded
echo Y > $D/link
i=0; while [ $i -lt $NP ]; do
    timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i (port $(port_of $i)) link not up"
    i=$((i + 1))
done
[ "$(links)" = "$ALLY" ] && pass "link mask full: $(links)" || fail "links: $(links), want $ALLY"

# Watches all peer links every 50 ms; a line for every change.
monitor() {
    prev=""
    while [ ! -e /tmp/mon.stop ]; do
        cur=$(links)
        [ "$cur" != "$prev" ] && echo "$cur" >> /tmp/mon.log
        prev=$cur
        sleep 0.05
    done
}

if [ "$ME" = "$VICTIM" ] && [ "$BOOT" = 1 ]; then
    barrier up
    case "$MODE" in replace|cycle) touch $SYNC/$ME.$MODE ;; *) touch $SYNC/$ME.kill ;; esac
    sleep 600                       # the harness kills this VM
    exit 0
fi
if [ "$ME" != "$VICTIM" ]; then
    rm -f /tmp/mon.stop /tmp/mon.log
    monitor &
    MON=$!
    barrier up
    VI=$(pidx_of $VP)
    if [ "$MODE" = flap ]; then
        # no event for the down: poll
        i=0; while [ "$(cat $D/peer$VI/link)" = Y ] && [ $i -lt 600 ]; do sleep 0.1; i=$((i + 1)); done
        [ "$(cat $D/peer$VI/link)" = N ]
    else
        timeout 60 sh -c "echo N > $D/peer$VI/link_event"
    fi && pass "peer$VI ($VICTIM) link down after the kill" || fail "peer$VI ($VICTIM) link did not go down"
    touch $SYNC/$ME.down
    # replace: the harness starts the VM again by itself
    if [ "$ME" = "$COORD" ] && [ "$MODE" != replace ]; then
        for v in $ALL; do
            [ "$v" = "$VICTIM" ] || wait_file $SYNC/$v.down 90 || fail "$v did not see $VICTIM go down"
        done
        touch $SYNC/$VICTIM.restart
    fi
    timeout 180 sh -c "echo Y > $D/peer$VI/link_event" &&
        pass "peer$VI ($VICTIM) link up again" || fail "peer$VI ($VICTIM) link did not come back"
    sleep 0.2
    touch /tmp/mon.stop; wait $MON
    log "link history (pidx 0..$((NP - 1))): $(tr '\n' ' ' < /tmp/mon.log)"
    # Every other pidx stays Y the whole time; pidx VI goes N and ends Y
    i=0; while [ $i -lt $NP ]; do
        col=$(cut -c$((i + 1)) /tmp/mon.log | tr -d '\n')
        if [ $i = "$VI" ]; then
            case "$col" in YN*Y) pass "peer$i: down then up ($col)" ;; *) fail "peer$i history $col" ;; esac
        else
            case "$col" in *N*) fail "peer$i went down ($col)" ;; *) pass "peer$i stayed up" ;; esac
        fi
        i=$((i + 1))
    done
    # The driver logs each peer's change: only the victim's peer went down
    downs=$(dmesg | grep -c "ntb_hw_qntb.*: peer .* link down")
    vdowns=$(dmesg | grep -c "ntb_hw_qntb.*: peer $VI (port $VP): link down")
    [ "$vdowns" -ge 1 ] && [ "$downs" = "$vdowns" ] && pass "dmesg: link down only for peer$VI ($vdowns)" ||
        fail "dmesg: $downs link down lines, $vdowns for peer$VI"
    if [ "$MODE" = flap ]; then
        dmesg | grep -q "ntb_hw_qntb.*: peer $VI (port $VP): link down and up" &&
            pass "dmesg: down reported with the up event" || fail "dmesg: no 'link down and up' for peer$VI"
    fi
    [ "$(links)" = "$ALLY" ] && pass "link mask full again" || fail "links after restart: $(links)"
else
    pass "restarted: all peers up again"
fi

# ntb_tool keeps working: the local scratchpads
want=$((0x5e00 + P))
echo $want > $D/spad0
[ $(($(cat $D/spad0))) = $want ] && pass "spad0" || fail "spad0: $(cat $D/spad0), want $want"
# Peer scratchpads (PEER_SEL) and peer doorbells: the driver paths run for
# every pidx (the device carries them from a later phase on; values unchecked)
i=0; while [ $i -lt $NP ]; do
    echo $want > $D/peer$i/spad0 && cat $D/peer$i/spad0 > /dev/null || fail "peer$i/spad0 access"
    i=$((i + 1))
done
echo "s 0x1" > $D/peer_db && pass "peer spad and peer doorbell writes" || fail "peer_db write"
barrier done
# A disabled local link reports every peer down at once
echo N > $D/link
[ "$(links)" = "$ALLN" ] && pass "all links down after link disable" || fail "links after disable: $(links)"
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
