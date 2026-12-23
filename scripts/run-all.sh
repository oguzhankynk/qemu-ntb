#!/bin/bash
# Runs every test in turn and prints a summary table.
# Usage: scripts/run-all.sh [test-name-filter]
# Builds first: ntbd, driver, test modules, tcpblast, initramfs.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/out/run-all"
FILTER="${1:-}"
mkdir -p "$OUT"

make -s -C "$ROOT/ntbd" || exit 1
make -s -C "$ROOT/driver" > /dev/null || exit 1
make -s -C "$ROOT/tests/kmod" > /dev/null || exit 1
make -s -C "$ROOT/upstream/ntb_tool-hex" > /dev/null || exit 1
make -s -C "$ROOT/upstream/ntb_tool-remove-uaf" > /dev/null || exit 1
gcc -O2 -static -Wall -Wextra -o "$ROOT/tests/tools/tcpblast" "$ROOT/tests/tools/tcpblast.c" || exit 1
"$ROOT/scripts/mkinitramfs.sh" > /dev/null || exit 1

# name | runner | test | environment [| a regex the VM logs must match]
#   pair:   two VMs (scripts/run-pair.sh)
#   single: both ends in one VM, loopback (scripts/run-single.sh)
#   fabric:<N>: N VMs (scripts/run-fabric.sh), also TWO_NODE=1 with N = 2
# f9-unplug-mw is always without fast-mw: a store through the mapping does not
# reach the device, so only the message path can hit it after its removal.
CASES=(
    "p2-basic|pair|tests/p2-basic.sh|"
    "p2-pingpong|pair|tests/p2-pingpong.sh|"
    "p2-adversarial|pair|tests/p2-adversarial.sh|"
    "p3-netdev|pair|tests/p3-netdev.sh|P3_MIB=4"
    "p3-netdev-dma|pair|tests/p3-netdev.sh|P3_MIB=64 TRANSPORT_PARAMS=use_dma=1"
    "p4-perf|pair|tests/p4-perf.sh|"
    "p5-selftest|single|tests/p5-selftest.sh|TIMEOUT=600"
    "p5-dma-adversarial|single|tests/p5-dma-adversarial.sh|"
    "p5-selftest-fix|single|tests/p5-selftest-fix.sh|TIMEOUT=600"
    "p5-db64|single|tests/p5-dma-adversarial.sh|QNTB_OPTS=doorbells=64 NTBD_OPTS=--doorbells=64"
    "p5-ntb_tool-uaf|single|tests/p5-ntb_tool-uaf.sh|"
    "p5-dmaengine-client|single|tests/p5-dmaengine-client.sh|"
    "p5-reconnect|reconnect|tests/p5-reconnect.sh|"
    "p7-peer-stall|stall|tests/p7-peer-stall.sh|"
    "p7-link-holdoff|single|tests/p5-selftest.sh|TIMEOUT=600 QNTB_OPTS_END2=link-dwell-ms=110|-device qntb,.*link-dwell-ms=110"
    "f9-dmareset|fabric:3|tests/f9-dmareset.sh|"
    "f9-unplug-bar0|fabric:3|tests/f9-dmaunplug.sh|QMP=1 ROOT_PORT=1 SMP=4 TEST_ARGS=healthy,busy,bar0w"
    "f9-unplug-mw|fabric:2|tests/f9-dmaunplug.sh|QMP=1 ROOT_PORT=1 SMP=4 TWO_NODE=1 FAST_MW=off QNTB_OPTS=call-timeout-ms=1000 TEST_ARGS=healthy,busy,mww"
    "f9-unplug-slow|fabric:3|tests/f9-dmaunplug.sh|QMP=1 ROOT_PORT=1 QNTB_OPTS_A=x-dma-chunk-delay-ms=3|-device qntb,.*x-dma-chunk-delay-ms=3"
    "f9-fnreset-slow|fabric:2|tests/f9-dmafnreset.sh|ROOT_PORT=1 QNTB_OPTS_A=x-dma-chunk-delay-ms=3|-device qntb,.*x-dma-chunk-delay-ms=3"
    "f9-sysreset-slow|fabric:2|tests/f9-dmasysreset.sh|QMP=1 QNTB_OPTS_A=x-dma-chunk-delay-ms=30|-device qntb,.*x-dma-chunk-delay-ms=30"
    "f8-twostall-spad|fabric:4|tests/f8-twostall.sh|QNTB_OPTS=call-timeout-ms=500 TEST_ARGS=spad"
)

fails=0
printf '%-20s %-6s %s\n' TEST RESULT DETAILS
for c in "${CASES[@]}"; do
    IFS='|' read -r name runner test envs logpat <<< "$c"
    [ -n "$FILTER" ] && [[ "$name" != *"$FILTER"* ]] && continue
    # p7-* and fabric tests need the QEMU-internal device
    if [[ "$name" == p7-* || "$runner" == fabric:* ]] && [ "${NTB_IMPL:-ntbd}" != qemu ]; then
        printf '%-20s %-6s %s\n' "$name" SKIP "needs NTB_IMPL=qemu"
        continue
    fi
    start=$(date +%s)
    if [[ "$runner" == fabric:* ]]; then
        env TIMEOUT=300 $envs "$ROOT/scripts/run-fabric.sh" "${runner#fabric:}" "$test" > "$OUT/$name.log" 2>&1
    else
        env TIMEOUT=300 $envs "$ROOT/scripts/run-$runner.sh" "$test" > "$OUT/$name.log" 2>&1
    fi
    rc=$?
    # Keep every case's logs in its own directory
    rm -rf "$OUT/$name"; mkdir -p "$OUT/$name"
    cp "$ROOT"/out/logs/*.log "$ROOT"/out/share/*.txt "$ROOT"/out/share/*.out "$OUT/$name/" 2>/dev/null
    detail=$(grep -hoE "mibps=[0-9.]+|[0-9]+ MBytes/s" "$OUT/$name.log" | tr '\n' ' ')
    # the case's setup really took effect (run-vm.sh logs the devices)
    if [ -n "$logpat" ] && ! grep -qE -- "$logpat" "$OUT/$name"/vm-*.log; then
        echo "=== FAILURE: no VM log line matches '$logpat'" >> "$OUT/$name.log"
        rc=1
    fi
    if [ $rc -eq 0 ]; then
        printf '%-20s %-6s %ss %s\n' "$name" OK $(( $(date +%s) - start )) "$detail"
    else
        printf '%-20s %-6s %s\n' "$name" FAIL "see $OUT/$name.log"
        fails=$((fails + 1))
    fi
done
echo "failed: $fails"
[ $fails -eq 0 ]
