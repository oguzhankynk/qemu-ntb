#!/bin/sh
# Fabric ports and per-peer link (runs under scripts/run-fabric.sh).
# Needs tests/kmod built (ntb_linkrec).
# Each VM loads ntb_hw_qntb and the ntb_linkrec client, which records the
# peer link mask that a client gets from ntb_link_is_up() at every link
# event. All peer links are down before link enable and up after. Then one
# VM (TEST_ARGS, default b) is killed and started again. On every other VM
# a client saw only that peer's link go down and come back: in the record
# of link events, the victim's bit goes 1 -> 0 -> 1 after the first full
# mask and no other bit is ever 0 again. The restarted VM sees all peers
# up again. Afterwards ntb_tool checks the ports (own port, the peers'
# ports in pidx order: the other ports, ascending), that every peer's
# scratchpad can be written and read back, and that a peer doorbell
# reaches every peer.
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
skip() { log "SKIP $*"; }
wait_file() { i=0; while [ ! -e "$1" ]; do i=$((i + 1)); [ $i -gt $(($2 * 10)) ] && return 1; sleep 0.1; done; }
barrier() {
    touch "$SYNC/$ME.$1"
    for v in $ALL; do wait_file "$SYNC/$v.$1" 120 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}

ALL=$(cat $SHARE/fabric.txt)
# TEST_ARGS: "<victim> [flap|replace|cycle]". flap: run with
# QNTB_OPTS=drop-link-down=on, so the device raises no event for the down;
# the driver must then report the down itself when the up event comes, and
# the client must see it (record; dmesg "link down and up").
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

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && insmod $SHARE/ntb_linkrec.ko || fail "modules"
dmesg | grep -q "fabric port $P of $N:" && pass "probe: fabric port $P of $N" ||
    fail "probe line: $(dmesg | grep ntb_hw_qntb | tail -n 3)"
DIRS=$(ls -d /sys/kernel/debug/ntb_linkrec/* 2>/dev/null)
[ "$(echo $DIRS | wc -w)" = 1 ] && pass "one NTB device" || fail "NTB devices: $DIRS"
LR=$(echo $DIRS | cut -d' ' -f1)

links() { cat $LR/link; }
ALLN=$(i=0; while [ $i -lt $NP ]; do printf N; i=$((i + 1)); done)
ALLY=$(i=0; while [ $i -lt $NP ]; do printf Y; i=$((i + 1)); done)
FULL=$(((1 << NP) - 1))
# wait_link <pidx> <Y|N> <seconds>
wait_link() { w=0; while [ "$(links | cut -c$(($1 + 1)))" != "$2" ]; do w=$((w + 1)); [ $w -gt $(($3 * 10)) ] && return 1; sleep 0.1; done; }
# Did the event record show pidx $1 down after all peers were up? A replaced
# VM can be back after its 100 ms hold-off, which sampling the link misses.
went_down() {
    up=""
    while read -r n m; do
        case "$m" in *[!0-9a-f]*|"") continue ;; esac
        m=$((0x$m))
        [ $m = $FULL ] && up=1
        [ -n "$up" ] && [ $(((m >> $1) & 1)) = 0 ] && return 0
    done < $LR/record
    return 1
}
# wait_down <pidx> <seconds>
wait_down() {
    w=0; sampled=no
    while :; do
        [ "$(links | cut -c$(($1 + 1)))" = N ] && sampled=yes
        went_down $1 && break
        w=$((w + 1)); [ $w -gt $(($2 * 10)) ] && return 1; sleep 0.1
    done
    log "INFO peer$1: down in the event record, seen by sampling too: $sampled"
}
[ "$(links)" = "$ALLN" ] && pass "all links down before link enable" || fail "links before enable: $(links)"

[ "$BOOT" = 1 ] && barrier loaded
echo Y > $LR/link
i=0; while [ $i -lt $NP ]; do
    wait_link $i Y 60 || fail "peer$i (port $(port_of $i)) link not up"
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

# The record of link events from the first full mask on: per pidx the bit
# at each event, repeats folded ("101": up, down, up again).
record_cols() {
    cat $LR/record > /tmp/rec.all
    grep -q 'not recorded' /tmp/rec.all && fail "link event record overflowed"
    grep -v 'not recorded' /tmp/rec.all > /tmp/rec
    seen=""; cols=""
    i=0; while [ $i -lt $NP ]; do eval "col$i="; i=$((i + 1)); done
    while read -r n m; do
        m=$((0x$m))
        [ -z "$seen" ] && [ $m != $FULL ] && continue
        seen=1
        i=0; while [ $i -lt $NP ]; do
            b=$(((m >> i) & 1))
            eval "c=\$col$i"
            [ "${c#"${c%?}"}" != "$b" ] && eval "col$i=\$c\$b"
            i=$((i + 1))
        done
    done < /tmp/rec
    cols=""; i=0; while [ $i -lt $NP ]; do eval "cols=\"\$cols \$col$i\""; i=$((i + 1)); done
    log "link events: $(wc -l < /tmp/rec), per pidx from the first full mask:$cols"
    [ -n "$seen" ] || fail "record: no event with all peers up"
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
    # replace: the link may be up again already, so the record decides
    if [ "$MODE" = replace ]; then wait_down $VI 60; else wait_link $VI N 60; fi &&
        pass "peer$VI ($VICTIM) link down after the kill" ||
        fail "peer$VI ($VICTIM) link did not go down"
    touch $SYNC/$ME.down
    # replace: the harness starts the VM again by itself
    if [ "$ME" = "$COORD" ] && [ "$MODE" != replace ]; then
        for v in $ALL; do
            [ "$v" = "$VICTIM" ] || wait_file $SYNC/$v.down 90 || fail "$v did not see $VICTIM go down"
        done
        touch $SYNC/$VICTIM.restart
    fi
    wait_link $VI Y 180 && pass "peer$VI ($VICTIM) link up again" ||
        fail "peer$VI ($VICTIM) link did not come back"
    sleep 0.2
    touch /tmp/mon.stop; wait $MON
    log "link history (pidx 0..$((NP - 1))): $(tr '\n' ' ' < /tmp/mon.log)"
    # What a client saw at the link events: pidx VI went down and came
    # back, every other pidx stayed up
    record_cols
    i=0; while [ $i -lt $NP ]; do
        eval "c=\$col$i"
        if [ $i = "$VI" ]; then
            # one kill, replace or flap: exactly one down
            [ "$c" = 101 ] && pass "client saw peer$i down then up once ($c)" ||
                fail "client saw peer$i as $c, want 101"
        else
            [ "$c" = 1 ] && pass "client saw peer$i up throughout" || fail "client saw peer$i as $c"
        fi
        i=$((i + 1))
    done
    # The 50 ms watch outside the callbacks agrees where it can see
    i=0; while [ $i -lt $NP ]; do
        col=$(cut -c$((i + 1)) /tmp/mon.log | tr -d '\n')
        if [ $i != "$VI" ]; then
            case "$col" in *N*) fail "peer$i went down ($col)" ;; *) pass "peer$i stayed up" ;; esac
        fi
        i=$((i + 1))
    done
    # The driver logs each peer's change: only the victim's peer went down.
    # Its lines are rate-limited per peer; should one be left out, skip.
    if dmesg | grep -q "qntb.*callbacks suppressed"; then
        skip "dmesg link lines: some were rate-limited"
    else
        downs=$(dmesg | grep -c "ntb_hw_qntb.*: peer .* link down")
        vdowns=$(dmesg | grep -c "ntb_hw_qntb.*: peer $VI (port $VP): link down")
        [ "$vdowns" -ge 1 ] && [ "$downs" = "$vdowns" ] && pass "dmesg: link down only for peer$VI ($vdowns)" ||
            fail "dmesg: $downs link down lines, $vdowns for peer$VI"
        if [ "$MODE" = flap ]; then
            dmesg | grep -q "ntb_hw_qntb.*: peer $VI (port $VP): link down and up" &&
                pass "dmesg: down reported with the up event" || fail "dmesg: no 'link down and up' for peer$VI"
        fi
    fi
    [ "$(links)" = "$ALLY" ] && pass "link mask full again" || fail "links after restart: $(links)"
else
    # restarted: since all its peers were up, none went down
    record_cols
    i=0; while [ $i -lt $NP ]; do
        eval "c=\$col$i"
        [ "$c" = 1 ] && pass "restarted: client saw peer$i up throughout" || fail "restarted: client saw peer$i as $c"
        i=$((i + 1))
    done
fi
# Nobody takes a link down before every VM has looked at its record
barrier checked
rmmod ntb_linkrec || fail "rmmod ntb_linkrec"

# ntb_tool: ports, and its files keep working
modprobe ntb_tool || fail "modprobe ntb_tool"
DIRS=$(ls -d /sys/kernel/debug/ntb_tool/* 2>/dev/null)
D=$(echo $DIRS | cut -d' ' -f1)
[ "$(cat $D/port)" = "$P" ] && pass "port $P" || fail "port: $(cat $D/port), want $P"
n=$(ls -d $D/peer[0-9]* | wc -l)
[ "$n" = "$NP" ] && pass "$NP peers" || fail "$n peers, want $NP"
ports=""; want=""
i=0; while [ $i -lt $NP ]; do
    ports="$ports $(cat $D/peer$i/port)"; want="$want $(port_of $i)"; i=$((i + 1))
done
[ "$ports" = "$want" ] && pass "peer ports in pidx order:$ports" || fail "peer ports:$ports, want$want"
want=$((0x5e00 + P))
echo $want > $D/spad0
[ $(($(cat $D/spad0))) = $want ] && pass "spad0" || fail "spad0: $(cat $D/spad0), want $want"
# ntb_linkrec disabled the link on remove
echo Y > $D/link
i=0; while [ $i -lt $NP ]; do
    timeout 60 sh -c "echo Y > $D/peer$i/link_event" || fail "ntb_tool: peer$i link not up"
    i=$((i + 1))
done
barrier toolup
# Peer scratchpads (PEER_SEL): this VM writes its slot 1 + P in every
# peer's scratchpads and reads it back from that peer. Peer doorbells:
# bit 8 + P reaches every peer. Reading db afterwards is a BAR0 read, so
# the posted writes have arrived when this VM reaches the barrier.
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); v=$((0x5f00 + P * 16 + q))
    echo $v > $D/peer$i/spad$((1 + P)) || fail "peer$i spad$((1 + P)) write"
    r=$(($(cat $D/peer$i/spad$((1 + P)))))
    [ "$r" = $v ] && pass "peer$i (port $q) spad$((1 + P)) read back" ||
        fail "peer$i (port $q) spad$((1 + P)): $r, want $v"
    i=$((i + 1))
done
echo "s $((1 << (8 + P)))" > $D/peer_db || fail "peer_db write"
cat $D/db > /dev/null
barrier peers
dbwant=0
i=0; while [ $i -lt $NP ]; do
    q=$(port_of $i); v=$((0x5f00 + q * 16 + P))
    r=$(($(cat $D/spad$((1 + q)))))
    [ "$r" = $v ] && pass "spad$((1 + q)) written by port $q" ||
        fail "spad$((1 + q)): $r, want $v from port $q"
    dbwant=$((dbwant | (1 << (8 + q))))
    i=$((i + 1))
done
db=$(($(cat $D/db) & 0xff00))
[ $db = $dbwant ] && pass "doorbells of all peers: $(printf %#x $db)" ||
    fail "doorbells $(printf %#x $db), want $(printf %#x $dbwant)"
echo "c $db" > $D/db
barrier done
# A disabled local link reports every peer down at once
echo Y > $D/link
echo N > $D/link
[ "$(cat $D/peer*/link | tr -d '\n')" = "$ALLN" ] && pass "all links down after link disable" ||
    fail "links after disable: $(cat $D/peer*/link | tr -d '\n')"
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
