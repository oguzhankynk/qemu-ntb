#!/bin/bash
# Runs one ntb_transport teardown test (tests/transport-teardown/) on two VMs.
# These tests reproduce upstream ntb_transport bugs, so they fail on kernels
# without the fixes; they are not part of run-all.sh. See
# docs/transport-teardown.md.
# Usage: scripts/run-transport-teardown.sh <test> [name=value ...]
#   <test>: t1-debugfs-rebind, t2-mw-freed, t3-unbind-under-load, t4-churn,
#   t5-linkup-race, t6-after-perf
#   name=value: rounds=N (t3, t4), procs=N, bytes=N (t3), variant=3a|3b (t2),
#   rounds=N (t6), maxdelay=MS, hog=N, ktrace=1 (t5),
#   dma=1 (t3, t4: ntb_transport use_dma=1, with a check that the queue uses
#   DMA; t3 then sends 1400-byte datagrams unless bytes= is given)
# Environment: KERNEL, INITRD (the kernel under test; default: the qemu-ntb
#   guest kernel), QNTB_KO (ntb_hw_qntb.ko built for that kernel; default:
#   driver/ntb_hw_qntb.ko), SMP (default 4), MEM (default 2G), TIMEOUT
#   (default 3600), NTB_IMPL (default qemu), HANG_GRACE (default 180: once
#   one guest has finished or the run is stopping, the other one gets this
#   many seconds before it is taken as hung and killed).
# Stop a long run early: echo manual > out/share/sync/stop
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="${1:?test name required}"; shift
T="${T##*/}"; T="${T%.sh}"
TEST="tests/transport-teardown/$T.sh"
[ -f "$ROOT/$TEST" ] || { echo "no such test: $TEST" >&2; exit 2; }

PARAMS="$(mktemp -d)"
trap 'rm -rf "$PARAMS"' EXIT
for kv in "$@"; do
    case "$kv" in *=*) ;; *) echo "bad parameter '$kv' (name=value)" >&2; exit 2 ;; esac
    n="${kv%%=*}"; v="${kv#*=}"
    case "$n" in
        rounds|procs|bytes|maxdelay|hog)
            case "$n:$v" in hog:0|maxdelay:0) ;; *:|*:*[!0-9]*|*:0) echo "$n must be a positive number" >&2; exit 2 ;; esac ;;
        ktrace)
            case "$v" in 1) ;; *) echo "ktrace must be 1" >&2; exit 2 ;; esac ;;
        variant)
            case "$v" in 3a|3b) ;; *) echo "variant must be 3a or 3b" >&2; exit 2 ;; esac ;;
        dma)
            case "$T" in t3-*|t4-*) ;; *) echo "dma= is for t3 and t4" >&2; exit 2 ;; esac
            case "$v" in 0) export TRANSPORT_PARAMS="" ;; 1) export TRANSPORT_PARAMS="use_dma=1" ;;
                *) echo "dma must be 0 or 1" >&2; exit 2 ;; esac
            continue ;;
        *) echo "unknown parameter '$n'" >&2; exit 2 ;;
    esac
    printf '%s\n' "$v" > "$PARAMS/x-$n"
done

# t3 with DMA: frames below ntb_transport's copy_bytes (1024) are copied by
# the CPU, so use 1400-byte datagrams unless bytes= was given
case "$T:${TRANSPORT_PARAMS:-}" in t3-*:*use_dma=1*)
    [ -e "$PARAMS/x-bytes" ] || printf '1400\n' > "$PARAMS/x-bytes" ;;
esac

case "$T" in t3-*|t4-*)
    gcc -O2 -static -Wall -Wextra -o "$ROOT/tests/tools/udpflood" "$ROOT/tests/tools/udpflood.c" ||
        { echo "building udpflood failed (a static libc is needed)" >&2; exit 1; } ;;
esac
rm -f "$ROOT"/out/share/x-* "$ROOT/out/share/udpflood"

export SMP="${SMP:-4}" MEM="${MEM:-2G}" TIMEOUT="${TIMEOUT:-3600}" NTB_IMPL="${NTB_IMPL:-qemu}"
EXTRA_SHARE="$ROOT/tests/transport-teardown/teardown-lib.sh"
case "$T" in t3-*|t4-*) EXTRA_SHARE+=" $ROOT/tests/tools/udpflood" ;; esac
if [ -n "${QNTB_KO:-}" ]; then
    # the guests load $SHARE/ntb_hw_qntb.ko: stage the module under that name
    cp "$QNTB_KO" "$PARAMS/ntb_hw_qntb.ko" || exit 1
    EXTRA_SHARE+=" $PARAMS/ntb_hw_qntb.ko"
fi
EXTRA_SHARE+=" $(ls "$PARAMS"/x-* 2>/dev/null | tr '\n' ' ')"
export EXTRA_SHARE

# A guest hung in the kernel (the deadlocks these tests look for hang rmmod
# or unbind) would keep its VM alive until TIMEOUT. Once one guest has
# written its result, or the run is stopping, give the other HANG_GRACE
# seconds and then kill its QEMU; its serial log keeps the hung-task
# reports, so the run still fails.
watchdog() {
    local since=""
    sleep 5
    while :; do
        if [ -e "$ROOT/out/share/sync/stop" ] ||
           grep -qs "^RESULT:" "$ROOT/out/share/result-a.txt" "$ROOT/out/share/result-b.txt"; then
            since="${since:-$SECONDS}"
            if [ $((SECONDS - since)) -ge "${HANG_GRACE:-180}" ]; then
                for n in a b; do
                    grep -qs "^RESULT:" "$ROOT/out/share/result-$n.txt" && continue
                    echo "=== guest $n still running ${HANG_GRACE:-180} s after the other side stopped: killing it" >&2
                    pkill -f "qntb.name=$n .*path=$ROOT/out/share" 2>/dev/null
                done
                return
            fi
        fi
        sleep 2
    done
}
watchdog &
WD=$!

"$ROOT/scripts/run-pair.sh" "$TEST"
rc=$?
kill "$WD" 2>/dev/null
# Per-round files the tests leave next to the results
for f in "$ROOT"/out/share/{bug,rounds,churn,mem,dma,linkup,window,trace-*}*.txt; do
    [ -e "$f" ] && echo "=== $(basename "$f"): $f"
done
exit $rc
