#!/bin/sh
# Stock ntb_pingpong on every port of a fabric (runs under
# scripts/run-fabric.sh). ntb_pingpong pings the next higher port whose
# link is up (the highest port wraps to the lowest): it writes its count to
# that peer's scratchpad 0 and its message register 0 and rings doorbell
# BIT(that port); a peer doorbell reaches every port, and only the target
# has the bit unmasked. Checks: every port's count advances, every port
# pings the next port, the scratchpad values a port receives keep growing,
# and ntb_pingpong logs no error. With message registers (the default),
# each pong also reads message register 0: it must hold the same count as
# the scratchpad and name the port before us as its source. With
# QNTB_OPTS=msg=off (out/share/qntb-opts) ntb_pingpong must say that
# messages are unsupported and use the scratchpad only. Then the last VM
# unloads ntb_pingpong (its link goes down): the ring closes over the
# others, whose counts keep advancing.
# TEST_ARGS: run seconds (default 10).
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
N=0; P=-1; LAST=""
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); LAST=$v; done
read -r SECS < $SHARE/test-args; SECS=${SECS:-10}
DELAY=50
MSG=on; grep -q 'msg=off' $SHARE/qntb-opts 2>/dev/null && MSG=off
log "fabric: $ME port $P of $N, ${SECS} s, delay_ms $DELAY, msg $MSG"

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko || fail "ntb_hw_qntb"
barrier loaded
modprobe ntb_pingpong delay_ms=$DELAY dyndbg=+p || fail "modprobe ntb_pingpong"
C=$(ls /sys/kernel/debug/ntb_pingpong/*/count 2>/dev/null | head -n 1)
[ -n "$C" ] && pass "ntb_pingpong bound" || fail "ntb_pingpong did not bind: $(dmesg | grep -i pingpong | tail -n 2)"
count() { cat $C 2>/dev/null || echo -1; }
barrier started
sleep 3                         # every link comes up, the ring settles
dmesg -c > /tmp/early           # the checks below look at the settled ring
c0=$(count); sleep $SECS; c1=$(count)
# a single token going round N ports reaches each one every N * DELAY ms;
# want at least half of that
min=$((SECS * 1000 / DELAY / N / 2))
[ $((c1 - c0)) -ge $min ] && pass "count advanced $c0 -> $c1 in $SECS s" ||
    fail "count $c0 -> $c1 in $SECS s (want at least +$min)"

next=$(( (P + 1) % N ))
dmesg | grep "Ping port" > /tmp/ping
got=$(sed -n 's/.*Ping port \([0-9]*\) .*/\1/p' /tmp/ping | sort -u | tr '\n' ' ')
[ "$got" = "$next " ] && pass "pings went to port $next only ($(wc -l < /tmp/ping) pings)" ||
    fail "pings went to ports: $got (want $next)"
# the scratchpad value a pong reads is the count of the port before us
dmesg | sed -n 's/.*Pong spad \(0x[0-9a-f]*\),.*/\1/p' > /tmp/pong
n=$(wc -l < /tmp/pong); prev=-1; dec=0
while read -r v; do v=$((v)); [ $v -lt $prev ] && dec=$((dec + 1)); prev=$v; done < /tmp/pong
[ "$n" -ge "$min" ] && [ $dec = 0 ] && pass "$n pongs, spad values grow to $prev" ||
    fail "$n pongs, $dec times the spad value went back"
# the message register: same count as the scratchpad, from the port
# before us (ntb_pingpong logs "Pong spad <v>, msg <v> (port <p>)")
prevp=$(( (P + N - 1) % N ))
if [ $MSG = on ]; then
    dmesg | sed -n 's/.*Pong spad \(0x[0-9a-f]*\), msg \(0x[0-9a-f]*\) (port \([0-9]*\)).*/\1 \2 \3/p' > /tmp/pongm
    bad=$(awk -v p=$prevp '$1 != $2 || $3 != p' /tmp/pongm | wc -l)
    [ "$(wc -l < /tmp/pongm)" -ge "$min" ] && [ "$bad" = 0 ] &&
        pass "$(wc -l < /tmp/pongm) pongs: message 0 holds the count, from port $prevp" ||
        fail "message path: $bad of $(wc -l < /tmp/pongm) pongs differ ($(awk -v p=$prevp '$1 != $2 || $3 != p' /tmp/pongm | head -n 2 | tr '\n' ';'))"
    grep -q "Messages unsupported" /tmp/early && fail "ntb_pingpong says messages are unsupported"
else
    grep -q "Messages unsupported" /tmp/early && pass "msg=off: ntb_pingpong uses the scratchpad only" ||
        fail "msg=off: no 'Messages unsupported' from ntb_pingpong"
fi
# errors from the probe and link-up too ("Messages unsupported": msg=off)
grep -iE "ntb_pingpong.*(unsupported|error|fail)" /tmp/early | grep -v "Messages unsupported" &&
    fail "ntb_pingpong error lines (probe, link-up)"
dmesg | grep -iE "ntb_pingpong.*(unsupported|error|fail)" && fail "ntb_pingpong error lines"

# the last port leaves; the ring closes over the others
barrier checked
if [ "$ME" = "$LAST" ]; then
    rmmod ntb_pingpong || fail "rmmod ntb_pingpong"
    touch $SYNC/$ME.left
else
    wait_file $SYNC/$LAST.left 60 || fail "$LAST did not leave"
    sleep 2
    c0=$(count); sleep 5; c1=$(count)
    [ $((c1 - c0)) -ge $((min / 2)) ] && pass "without port $((N - 1)): count advanced $c0 -> $c1 in 5 s" ||
        fail "without port $((N - 1)): count $c0 -> $c1 in 5 s"
    if [ "$P" = $((N - 2)) ]; then
        dmesg | grep "Ping port" | tail -n 3 | grep -q "Ping port 0 " &&
            pass "port $P now pings port 0" || fail "port $P pings: $(dmesg | grep 'Ping port' | tail -n 1)"
    fi
    barrier others
    rmmod ntb_pingpong || fail "rmmod ntb_pingpong"
fi
[ "$ME" = "$LAST" ] && barrier others
barrier done
rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod ntb_hw_qntb"
log "RESULT: $FAILS failures"
