#!/bin/sh
# A stopped peer on a fabric, without DMA (runs under scripts/run-fabric.sh,
# meant for 4 VMs). The other VMs run ntb_tool traffic among themselves:
# peer scratchpad write and read back to each other non-stopped peer, a
# peer doorbell (it goes to every peer whose link is up, the stopped one
# too) and a db read. Then the harness stops the last VM's QEMU (SIGSTOP).
#
# Expected (design: doorbells are broadcast, so a read after a doorbell
# also waits for the stopped peer until its connection times out): a few
# operations wait up to about the keepalive timeout (2 s), once, then the
# stopped peer's link bit goes down and the traffic among the others runs
# again at 70 % or more of its earlier rate, with no operation that starts
# after the down (plus 200 ms) taking more than 200 ms, finished or not. After SIGCONT the stopped VM comes back: every link
# is up again and its scratchpads work both ways.
# Each traffic VM logs every operation slower than 50 ms and the worst one,
# with times relative to the moment the stop was asked for. Needs N >= 3.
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
    for v in $ALL; do wait_file "$SYNC/$v.$1" 180 || { fail "barrier $1 timed out ($v)"; return 1; }; done
}
now_ms() { bash -c 'echo $(( ${EPOCHREALTIME/./} / 1000 ))'; }

ALL=$(cat $SHARE/fabric.txt)
N=0; P=-1; LAST=""
for v in $ALL; do [ "$v" = "$ME" ] && P=$N; N=$((N + 1)); LAST=$v; done
NP=$((N - 1))
port_of() { if [ "$1" -lt "$P" ]; then echo "$1"; else echo $(($1 + 1)); fi; }
FIRST=$(echo $ALL | cut -d' ' -f1)
log "fabric: $ME port $P of $N, stopped VM $LAST (port $NP)"
[ $N -ge 3 ] || { fail "needs N >= 3 (traffic between two VMs that keep running)"; log "RESULT: $FAILS failures"; exit 0; }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko && modprobe ntb_tool || fail "modules"
D=$(ls -d /sys/kernel/debug/ntb_tool/* | head -n 1)
links() { cat $D/peer*/link | tr -d '\n'; }
wait_all_up() {
    i=0; while [ $i -lt $NP ]; do
        timeout $1 sh -c "echo Y > $D/peer$i/link_event" || fail "peer$i link not up ($2)"
        i=$((i + 1))
    done
}
echo Y > $D/link
wait_all_up 60 "start"
barrier up

if [ "$ME" = "$LAST" ]; then
    # stopped here by the harness; the guest notices nothing until SIGCONT
    wait_file $SYNC/$ME.resumed 300 || fail "never continued"
    wait_all_up 60 "after SIGCONT"
    [ "$(links)" = "$(printf 'Y%.0s' $(seq $NP))" ] && pass "all links up after SIGCONT" ||
        fail "links after SIGCONT: $(links)"
    barrier back
    i=0; while [ $i -lt $NP ]; do
        v=$((0x600d00 + P * 16 + $(port_of $i)))
        echo $v > $D/peer$i/spad$P
        [ $(($(cat $D/peer$i/spad$P))) = $v ] && pass "peer$i spad write and read back" ||
            fail "peer$i spad: $(cat $D/peer$i/spad$P), want $v"
        i=$((i + 1))
    done
    barrier spads
    barrier done
    echo N > $D/link
    rmmod ntb_tool && rmmod ntb_hw_qntb || fail "rmmod"
    log "RESULT: $FAILS failures"
    exit 0
fi

# ---- the VMs that keep running: traffic among themselves
VI=$((NP - 1))                       # the stopped VM's pidx (highest port)
cat > /tmp/traffic.sh <<EOF
#!/bin/bash
# one line per operation slower than 50 ms: "<start ms> <ms> <op>";
# /tmp/cur: "<start ms> <op>" of the operation in progress, replaced
# atomically (written to /tmp/cur.new, then renamed)
D=$D; P=$P; VI=$VI; NP=$NP
ms() { echo \$(( \${EPOCHREALTIME/./} / 1000 )); }
op() {
    local t0=\$(ms) t1
    echo "\$t0 \$2" > /tmp/cur.new && mv /tmp/cur.new /tmp/cur
    eval "\$1"
    t1=\$(ms)
    echo "0 idle" > /tmp/cur.new && mv /tmp/cur.new /tmp/cur
    [ \$((t1 - t0)) -gt 50 ] && echo "\$t0 \$((t1 - t0)) \$2" >> /tmp/slow
    n=\$((n + 1))
}
n=0; : > /tmp/slow
while [ ! -e /tmp/traffic.stop ]; do
    for ((i = 0; i < NP; i++)); do
        [ \$i = \$VI ] && continue
        op "echo \$n > \$D/peer\$i/spad\$P" "spad_write_peer\$i"
        op "cat \$D/peer\$i/spad\$P > /dev/null" "spad_read_peer\$i"
    done
    op "echo 's $((1 << (8 + P)))' > \$D/peer_db" "peer_db"
    op "cat \$D/db > /dev/null" "db_read"
    op "echo 'c 0xff00' > \$D/db" "db_clear"
    echo \$n > /tmp/ops
done
EOF
bash /tmp/traffic.sh &
TP=$!
ops() { cat /tmp/ops 2>/dev/null || echo 0; }
t_win=$(now_ms)
sleep 3
o0=$(ops)
[ "$o0" -gt 0 ] && pass "traffic runs ($o0 operations in 3 s)" || fail "no traffic"
# This VM's vCPU may itself wait in a BAR0 read while the peer is stopped,
# even before it gets here (the first VM asks for the stop), so slow
# operations are looked for from t_win on, before the traffic phase, and
# times are given from t_req (negative: before this VM got here).
t_req=$(now_ms)
[ "$ME" = "$FIRST" ] && touch $SYNC/$LAST.stop
wait_file $SYNC/$LAST.paused 60 || fail "$LAST not stopped"
while [ "$(cat $D/peer$VI/link)" != N ] &&
      [ $(($(now_ms) - t_req)) -lt 30000 ]; do sleep 0.05; done
t_down=$(now_ms)
[ "$(cat $D/peer$VI/link)" = N ] && pass "stopped peer's link down $((t_down - t_req)) ms after the request" ||
    fail "stopped peer's link still up $((t_down - t_req)) ms after the request"
i=0; while [ $i -lt $VI ]; do
    [ "$(cat $D/peer$i/link)" = Y ] || fail "peer$i link went down"
    i=$((i + 1))
done
o1=$(ops); sleep 5; o2=$(ops)
t_after=$(now_ms)
# an operation that began after the down and is still running
stuck() {
    read -r t0 what < /tmp/cur
    [ -n "$t0" ] || { fail "no current operation recorded at $1"; return; }
    [ "$t0" -gt $((t_down + 200)) ] && [ $(($(now_ms) - t0)) -gt 200 ] &&
        fail "$what running for $(($(now_ms) - t0)) ms at $1, started $((t0 - t_down)) ms after the down"
}
stuck "the end of the window"
[ $((o2 - o1)) -ge $((o0 * 5 * 7 / 30)) ] && pass "traffic after the down: $((o2 - o1)) ops in 5 s (before the stop: $o0 in 3 s)" ||
    fail "traffic after the down: $((o2 - o1)) ops in 5 s (before the stop: $o0 in 3 s)"
touch $SYNC/$ME.measured
if [ "$ME" = "$FIRST" ]; then
    for v in $ALL; do [ "$v" = "$LAST" ] || wait_file $SYNC/$v.measured 60; done
    touch $SYNC/$LAST.cont
fi
stuck "the SIGCONT request"
wait_file $SYNC/$LAST.resumed 60 || fail "$LAST not continued"
t_cont=$(now_ms)
timeout 60 sh -c "echo Y > $D/peer$VI/link_event" && pass "stopped peer back after $(($(now_ms) - t_cont)) ms" ||
    fail "stopped peer's link not up after SIGCONT"
sleep 1
touch /tmp/traffic.stop; wait $TP

# worst operation that began from the window until SIGCONT, and after the
# down (by start time: one still running at the end counts too)
worst=0; worst_at=0; worst_op=none; slow=0; late=0
while read -r t dt what; do
    [ $t -lt $t_win ] && continue
    [ $t -gt $t_cont ] && continue
    [ $dt -gt $worst ] && { worst=$dt; worst_at=$((t - t_req)); worst_op=$what; }
    [ $dt -gt 500 ] && slow=$((slow + 1))
    [ $t -gt $((t_down + 200)) ] && [ $t -lt $t_after ] && [ $dt -gt 200 ] && late=$((late + 1))
done < /tmp/slow
log "slow operations (>50 ms) begun until SIGCONT, <began ms after the request>:<ms>:<op>: $(awk -v w=$t_win -v s=$t_req -v c=$t_cont '$1 >= w && $1 <= c { printf "%d:%d:%s ", $1 - s, $2, $3 }' /tmp/slow)"
log "worst operation: $worst ms ($worst_op, began $worst_at ms after the request), link down seen $((t_down - t_req)) ms after the request, $(ops) operations"
[ $worst -le 3500 ] && pass "worst operation $worst ms, bounded by the keepalive timeout" ||
    fail "worst operation $worst ms"
[ $slow -le 2 ] && pass "$slow operations over 500 ms" || fail "$slow operations over 500 ms"
[ $late = 0 ] && pass "no operation begun after the down took over 200 ms" ||
    fail "$late operations over 200 ms after the link was down"
barrier back
barrier spads
r=$(($(cat $D/spad$NP)))
[ $r = $((0x600d00 + NP * 16 + P)) ] && pass "spad$NP written by the stopped VM after SIGCONT" ||
    fail "spad$NP: $(printf %#x $r)"
echo $((0xbeef00 + P)) > $D/peer$VI/spad$P
[ $(($(cat $D/peer$VI/spad$P))) = $((0xbeef00 + P)) ] && pass "spad write and read back to the VM that was stopped" ||
    fail "spad to the VM that was stopped"
barrier done
echo N > $D/link
rmmod ntb_tool && rmmod ntb_hw_qntb && pass "modules removed" || fail "rmmod"
log "RESULT: $FAILS failures"
