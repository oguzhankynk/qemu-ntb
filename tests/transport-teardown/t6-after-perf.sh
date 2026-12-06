#!/bin/sh
# Scratchpads left by another NTB client: each round both sides run
# ntb_perf (which leaves its own values in the scratchpads), remove it,
# then load ntb_transport + ntb_netdev. The link must come up within 30 s
# and ping must work. Without a scratchpad clear at ntb_transport probe,
# link setup can start from ntb_perf's values.
# Parameters (/mnt/share/x-*): rounds (20).
. /mnt/share/teardown-lib.sh
ROUNDS=$(param rounds 20)
number rounds "$ROUNDS"
log "rounds=$ROUNDS"
load_hw || finish
r=0; ok=0
while [ $r -lt $ROUNDS ]; do
    r=$((r + 1))
    barrier "start$r" || break
    modprobe ntb_perf || { fail "round $r: modprobe ntb_perf"; stop_run bug; break; }
    barrier "perf$r" || break
    D=$(ls -d /sys/kernel/debug/ntb_perf/* | head -n 1)
    i=0
    until grep -q "Link status: up" $D/info 2>/dev/null || [ $i -gt 200 ]; do
        i=$((i + 1)); sleep 0.1
    done
    if [ "$ME" = a ]; then
        n=0
        until echo 0 > $D/run 2>/dev/null || [ $n -ge 10 ]; do n=$((n + 1)); sleep 0.5; done
        [ $n -lt 10 ] && cat $D/run > /dev/null 2>&1
    fi
    barrier "ran$r" 60 || break
    rmmod ntb_perf || { fail "round $r: rmmod ntb_perf"; stop_run bug; break; }
    barrier "noperf$r" || break
    load_transport || break
    wait_carrier 30; rc=$?
    [ $rc = 2 ] && break
    if [ $rc != 0 ]; then
        fail "round $r: carrier down after ntb_perf"
        { echo "round $r: carrier down"; dmesg | tail -n 30; } >> $SHARE/churn-$ME.txt
        stop_run bug; break
    fi
    barrier "up$r" 60 || break
    ip neigh flush dev $IF
    ping -c 3 -W 3 $PIP > /dev/null 2>&1 || { fail "round $r: ping $PIP"; stop_run bug; break; }
    if kernel_bug; then log "kernel bug report in round $r"; stop_run bug; break; fi
    barrier "pinged$r" 60 || break
    unload_transport || { fail "round $r: rmmod"; stop_run bug; break; }
    ok=$r
done
log "rounds completed: $ok of $ROUNDS"
rounds_verdict $ok $ROUNDS
stopped || barrier end 120
finish
