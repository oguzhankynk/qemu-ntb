#!/bin/sh
# Evidence for the upstream regression and test of its fix (docs/UPSTREAM-NOTES.md):
#  1. unmodified ntb_test.sh + the kernel's ntb_tool -> must fail in the MW test
#  2. ntb_test.sh, only its MSI wait fixed (§6 there), + the fixed ntb_tool
#     -> must pass completely
SHARE=/mnt/share
RES=$SHARE/result-a.txt
FAILS=0
: > "$RES"
log()  { echo "[fix] $*"; echo "$*" >> "$RES"; }
export PATH=/usr/local/bin:$PATH

modprobe ntb && insmod $SHARE/ntb_hw_qntb.ko || { log "FAIL modules"; FAILS=1; }
set -- $(for d in /sys/bus/pci/devices/*; do
    [ "$(cat $d/vendor):$(cat $d/device)" = "0x1af4:0x10f0" ] && basename $d; done)
T=/usr/share/ntb/ntb_test.orig.sh
TW=/usr/share/ntb/ntb_test.msiwait.sh

# -C: the selftest must not clean up itself. Removing ntb_tool while the
# half-finished MW setup is still in place crashes ntb_tool's remove path (a
# separate upstream bug, docs/UPSTREAM-NOTES.md §2), so we close the MWs first.
bash $T -C -p 16 "$1" "$2" > /tmp/stock.out 2>&1; rc=$?
cp /tmp/stock.out $SHARE/selftest-stock.out
for f in /sys/kernel/debug/ntb_tool/*/peer0/peer_mw_trans*; do echo 0:0 > $f 2>/dev/null; done
for f in /sys/kernel/debug/ntb_tool/*/peer0/mw_trans*; do echo 0 > $f 2>/dev/null; done
modprobe -r ntb_tool ntb_pingpong ntb_perf ntb_msi_test 2>/dev/null
lsmod | grep -q "^ntb_tool" && { log "FAIL could not remove ntb_tool"; FAILS=$((FAILS + 1)); }
if [ $rc -ne 0 ] && grep -q "peer_mw_trans\|write error: Invalid argument" /tmp/stock.out; then
    log "PASS with the kernel's ntb_tool the unmodified selftest fails in the MW test (regression confirmed)"
else
    log "FAIL the expected regression did not show (exit $rc)"; FAILS=$((FAILS + 1))
fi

# Fresh device state for the second run (the selftest expects clean doorbells)
rmmod ntb_hw_qntb && insmod $SHARE/ntb_hw_qntb.ko
TOOL=$(modinfo -n ntb_tool)
cp $SHARE/ntb_tool-fixed.ko "$TOOL"
log "ntb_tool replaced: $TOOL"
bash $TW -p 16 "$1" "$2" > /tmp/fixed.out 2>&1; rc=$?
cp /tmp/fixed.out $SHARE/selftest-fixed.out
if [ $rc -eq 0 ]; then
    log "PASS with the fixed ntb_tool the selftest passes ($(grep -c Passed /tmp/fixed.out) Passed)"
else
    log "FAIL selftest with the fix: exit $rc: $(tail -n 2 /tmp/fixed.out | tr '\n' ' ')"; FAILS=$((FAILS + 1))
fi
# Parser checks (size 0 only frees the window, so no link is needed)
modprobe ntb_tool
F=/sys/kernel/debug/ntb_tool/$2/peer0/peer_mw_trans0
if echo 0x1000:0 > $F 2>/dev/null; then log "PASS hex address accepted"
else log "FAIL hex address rejected"; FAILS=$((FAILS + 1)); fi
for bad in -1:16384 0x1000:-1 0x1000:16384x 0x1000: 0x1000 :16384; do
    if echo "$bad" > $F 2>/dev/null; then log "FAIL '$bad' accepted"; FAILS=$((FAILS + 1))
    else log "PASS '$bad' rejected"; fi
done
# a hexadecimal size is a size, not 0: either the window is mapped with it,
# or the write fails; it must not "succeed" with nothing mapped
if echo 0x1000:0x1000 > $F 2>/dev/null; then
    if grep -q "Window Size.*0x0*1000$" $F; then log "PASS hex size 0x1000 maps 4096 bytes"
    else log "FAIL 0x1000:0x1000 accepted without mapping 0x1000 bytes"; FAILS=$((FAILS + 1)); fi
    echo 0:0 > $F
else
    log "PASS 0x1000:0x1000 refused by the device, not taken for size 0"
fi
rmmod ntb_tool
log "RESULT: $FAILS failures"
