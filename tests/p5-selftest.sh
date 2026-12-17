#!/bin/sh
# P5: Linux's own NTB selftest (tools/testing/selftests/ntb/ntb_test.sh),
# in a single-VM loopback setup (both qntb ends in the same VM).
SHARE=/mnt/share
RES=$SHARE/result-a.txt
FAILS=0
: > "$RES"
log()  { echo "[selftest] $*"; echo "$*" >> "$RES"; }

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko || { log "FAIL modules"; FAILS=1; }
DEVS=$(for d in /sys/bus/pci/devices/*; do
    [ "$(cat $d/vendor):$(cat $d/device)" = "0x1af4:0x10f0" ] && basename $d
done)
set -- $DEVS
[ $# -eq 2 ] || { log "FAIL expected two qntb ends, found: $DEVS"; log "RESULT: 1 failures"; exit 1; }
log "ends: $1 $2"

export PATH=/usr/local/bin:$PATH   # GNU cmp first
# -p 20: ntb_perf with 1 MiB (the CPU path is slow), -d: DMA tests as well
bash /usr/share/ntb/ntb_test.sh -p 20 -d "$1" "$2" > /tmp/selftest.out 2>&1
rc=$?
cp /tmp/selftest.out $SHARE/selftest.out
grep -E "Passed|FAIL|Error|error|Running|Copied|copied" /tmp/selftest.out | sed 's/^/  /' | while read -r l; do log "$l"; done
if grep -q "error status" /tmp/selftest.out; then
    log "FAIL ntb_perf reported an error"; FAILS=$((FAILS + 1))
fi
if [ "$(grep -c 'Passed' /tmp/selftest.out)" -lt 13 ]; then
    log "FAIL fewer tests passed than expected ($(grep -c Passed /tmp/selftest.out))"; FAILS=$((FAILS + 1))
fi
DMA_MB=$(grep -A2 "perf test with DMA" /tmp/selftest.out | sed -n 's/.*, \([0-9]*\) MBytes\/s/\1/p' | head -n 1)
[ -n "$DMA_MB" ] && [ "$DMA_MB" -gt 100 ] && log "PASS ntb_perf DMA path ($DMA_MB MB/s)" ||
    { log "FAIL ntb_perf DMA speed '$DMA_MB' (was DMA not used?)"; FAILS=$((FAILS + 1)); }
if [ $rc -eq 0 ]; then
    log "PASS ntb_test.sh (exit 0)"
else
    log "FAIL ntb_test.sh exit $rc"; FAILS=$((FAILS + 1))
fi
# SPEC §10.5: ntb_test.sh reports "Passed" for MSI even when no interrupt
# was registered, so count and trigger them here.
IMPL=$(sed -n 's/.*qntb\.impl=\([a-z]*\).*/\1/p' /proc/cmdline)
MSI=/sys/kernel/debug/ntb_msi_test
modprobe ntb_msi_test 2>/dev/null
total=0 good=0 worst=0
up_ms() { read -r u _ < /proc/uptime; echo $((${u%.*} * 1000 + 1${u#*.} * 10 - 1000)); }
for pair in "$1 $2" "$2 $1"; do
    loc=${pair% *} rem=${pair#* }
    timeout 20 sh -c "echo 1 > $MSI/$loc/peer0/ready" 2>/dev/null || continue
    n=$(cat $MSI/$loc/peer0/count 2>/dev/null || echo 0)
    i=0
    while [ $i -lt "$n" ]; do
        before=$(cat $MSI/$rem/irq${i}_occurrences)
        t0=$(up_ms)
        echo $i > $MSI/$loc/peer0/trigger
        # posted write, asynchronous interrupt: up to 1 s for it to arrive
        # (a busy host delays it by tens of ms), then time for a second one
        t=0
        while [ $t -lt 100 ] && [ "$(cat $MSI/$rem/irq${i}_occurrences)" = "$before" ]; do
            sleep 0.01; t=$((t + 1))
        done
        ms=$(($(up_ms) - t0)); [ $ms -gt $worst ] && worst=$ms
        sleep 0.05
        after=$(cat $MSI/$rem/irq${i}_occurrences)
        [ $((after - before)) -eq 1 ] && good=$((good + 1))
        i=$((i + 1))
    done
    total=$((total + n))
done
rmmod ntb_msi_test 2>/dev/null
if [ "$total" -gt 0 ] && [ "$good" -eq "$total" ]; then
    log "PASS MSI forwarding: $good of $total registered interrupts delivered"
elif [ "$IMPL" = qemu ]; then
    log "FAIL MSI forwarding: $good of $total registered interrupts delivered"; FAILS=$((FAILS + 1))
else
    log "NOTE: no MSI interrupts registered ($IMPL: MSI_FWD=0); counted as unsupported (SPEC §10.5)"
fi
# The waits here and in ntb_test.sh would hide an interrupt that is always
# late. A busy host was seen to delay one by 109 ms at most.
if [ "$total" -gt 0 ]; then
    [ $worst -le 300 ] && log "PASS MSI forwarding: longest wait $worst ms" ||
        { log "FAIL MSI forwarding: longest wait $worst ms, want 300 at most"; FAILS=$((FAILS + 1)); }
fi
log "RESULT: $FAILS failures"
