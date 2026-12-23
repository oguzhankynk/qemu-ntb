# Shared test harness, sourced by run-pair.sh, run-single.sh and others.
# Needs: ROOT, TEST. Sets: OUT, LOGS, SHARE, RUN, TIMEOUT.

OUT="$ROOT/out"
LOGS="$OUT/logs"
SHARE="$OUT/share"
RUN="${XDG_RUNTIME_DIR:-/tmp}/qntb-$$"
TIMEOUT="${TIMEOUT:-300}"
HARNESS_FAIL=0

# Signatures of the kernel's bug detectors: if one shows up in a guest log the
# test fails (lockdep, sleeping in atomic, oops, panic, hangs, corruption).
KPAT='BUG:|WARNING:|Oops|Kernel panic|general protection fault|Call Trace:'
KPAT+='|sleeping function called|possible circular locking|possible recursive locking'
KPAT+='|inconsistent lock state|blocked for more than|soft lockup|hard LOCKUP'
KPAT+='|rcu: INFO|self-detected stall|UBSAN:|KFENCE:|KASAN:|list_add corruption|list_del corruption'
# Not bugs: boot notes about the host CPU's vulnerabilities and mitigations
# (on some CI hosts: "Speculative Return Stack Overflow: WARNING: ...")
KIGNORE='admin-guide/hw-vuln/'

harness_fail() {
    echo "=== FAILURE: $*"
    HARNESS_FAIL=1
}

# Cleans the shared directory and copies the files the test needs.
prepare_share() {
    mkdir -p "$LOGS" "$SHARE"
    mkdir -m 700 "$RUN"
    # Results and files left by earlier runs must not produce a false pass
    rm -rf "$SHARE/sync" "$SHARE"/result-*.txt "$SHARE"/*.out "$SHARE"/*.txt \
           "$SHARE"/*.sha "$SHARE"/*.ko "$SHARE/autorun.sh"
    rm -f "$LOGS"/vm-*.log "$LOGS/ntbd.log"
    mkdir -p "$SHARE/sync"
    printf '%s\n' "${P3_MIB:-4}" > "$SHARE/p3-mib"
    printf '%s\n' "${TRANSPORT_PARAMS:-}" > "$SHARE/transport-params"
    cp "$ROOT/driver/ntb_hw_qntb.ko" "$SHARE/"
    cp "$ROOT"/tests/kmod/*.ko "$SHARE/" 2>/dev/null || true
    cp "$ROOT/upstream/ntb_tool-hex/build/ntb_tool.ko" "$SHARE/ntb_tool-fixed.ko" 2>/dev/null || true
    cp "$ROOT/upstream/ntb_tool-remove-uaf/build/ntb_tool.ko" "$SHARE/ntb_tool-uaf-fixed.ko" 2>/dev/null || true
    [ -x "$ROOT/tests/tools/tcpblast" ] && cp "$ROOT/tests/tools/tcpblast" "$SHARE/"
    cp "$ROOT/$TEST" "$SHARE/autorun.sh" 2>/dev/null || cp "$TEST" "$SHARE/autorun.sh"
    # EXTRA_SHARE: more files for the guest (space-separated paths)
    for f in ${EXTRA_SHARE:-}; do cp "$f" "$SHARE/"; done
}

# NTB_IMPL=qemu: the device lives inside QEMU, there is no ntbd to run.
NTB_IMPL="${NTB_IMPL:-ntbd}"
export NTB_IMPL

start_ntbd() {
    if [ "$NTB_IMPL" = qemu ]; then
        NTBD=""
        return 0
    fi
    # NTBD_OPTS: extra ntbd options (word-split on purpose)
    # shellcheck disable=SC2086
    "$ROOT/ntbd/ntbd" ${NTBD_OPTS:-} "$@" "$RUN/a.sock" "$RUN/b.sock" > "$LOGS/ntbd.log" 2>&1 &
    NTBD=$!
    for _ in $(seq 50); do
        [ -S "$RUN/a.sock" ] && [ -S "$RUN/b.sock" ] && return 0
        sleep 0.1
    done
    harness_fail "ntbd did not open its sockets"
}

# ntbd must live through the test; a clean SIGTERM shutdown returns 0.
stop_ntbd() {
    local rc
    [ -n "${NTBD:-}" ] || { rm -rf "$RUN"; return 0; }
    if ! kill -0 "$NTBD" 2>/dev/null; then
        wait "$NTBD"; rc=$?
        harness_fail "ntbd died during the test (exit $rc)"
        return
    fi
    kill -TERM "$NTBD"
    wait "$NTBD"; rc=$?
    [ $rc -eq 0 ] || harness_fail "ntbd exited with $rc on shutdown"
    rm -rf "$RUN"
}

# VM exit code: 124 = timeout (the guest did not finish and power off).
check_vm_rc() {
    local name=$1 rc=$2
    if [ "$rc" -eq 124 ]; then
        harness_fail "VM $name timed out (${TIMEOUT}s)"
    elif [ "$rc" -ne 0 ]; then
        harness_fail "VM $name exit $rc"
    fi
}

check_kernel_log() {
    local name=$1
    if grep -E "$KPAT" "$LOGS/vm-$name.log" | grep -qvF "$KIGNORE"; then
        harness_fail "VM $name: kernel warning"
        grep -E "$KPAT" "$LOGS/vm-$name.log" | grep -vF "$KIGNORE" | head -n 8
        known_bug "$name"
    fi
}

# A test may name known guest bugs in out/share/known-bugs.txt, lines of
# "<regex><tab><regex><tab><text>". A kernel report (see kernel_reports) that
# matches the first regex and not the second gets another line naming the bug.
# The run fails all the same.
known_bug() {
    local re not text report
    [ -f "$SHARE/known-bugs.txt" ] || return 0
    while IFS= read -r report; do
        while IFS=$'\t' read -r re not text; do
            [ -n "$re" ] && [ -n "$not" ] && [ -n "$text" ] || continue
            grep -qE -- "$re" <<< "$report" && ! grep -qE -- "$not" <<< "$report" &&
                echo "=== FAILURE (known guest bug): VM $1: ${report%% ;*}: $text"
        done < "$SHARE/known-bugs.txt"
    done < <(kernel_reports "$LOGS/vm-$1.log")
    return 0
}

# Prints each BUG, WARNING, Oops or KASAN report of a VM log as one line:
#   <header> ; <modules> ; <workqueue> ; stack: <f> <f> ; maybe: <f> ; freed: <f> <f> ;
# stack is where it happened (with the function at RIP), maybe the entries of
# that trace marked "?", freed the stack that freed the object (KASAN).
kernel_reports() {
    tr -d '\r' < "$1" | sed -E 's/^\[ *[0-9]+\.[0-9]+\] ?(\[ *[CT][0-9]+\] )?//' | awk '
        function flush() {
            if (head != "")
                print head " ; " mods " ; " wq " ; stack:" stack " ; maybe:" maybe " ; freed:" freed " ;"
            head = mods = wq = stack = maybe = freed = sec = ""
        }
        /BUG: |WARNING: |general protection fault|Oops: / {
            # "Oops:" also follows the BUG line of the same report
            if (!(/Oops: / && head ~ /BUG: / && stack == "")) { flush(); head = $0 }
            next
        }
        head == "" { next }
        /---\[ end trace/ { flush(); next }
        /^Modules linked in:/ { mods = $0; next }
        /^Workqueue:/ { wq = $0; next }
        /^RIP: 0010:/ && stack == "" { split($2, r, ":"); sub(/\+.*/, "", r[2]); stack = " " r[2]; next }
        /^ *Call Trace:/ { if (sec == "") sec = "stack"; next }
        /^Freed by/ { sec = "freed"; next }
        /<\/TASK>/ || /^$/ || /^[A-Z][a-z]+ .*:$/ { if (sec != "") sec = "none"; next }
        sec == "stack" || sec == "freed" {
            f = $1 == "?" ? $2 : $1
            if (f !~ /\+0x/) next
            sub(/\+.*/, "", f)
            if (sec == "freed") freed = freed " " f
            else if ($1 == "?") maybe = maybe " " f
            else stack = stack " " f
        }
        END { flush() }'
}

check_result() {
    local name=$1
    echo "=== $name"
    if [ ! -s "$SHARE/result-$name.txt" ]; then
        harness_fail "VM $name wrote no result (see $LOGS/vm-$name.log)"
        return
    fi
    cat "$SHARE/result-$name.txt"
    grep -q "^RESULT: 0 failures$" "$SHARE/result-$name.txt" || harness_fail "VM $name reported test failures"
}

# On interruption (Ctrl-C, timeout signal) or unexpected exit, do not leave
# ntbd or QEMU behind.
harness_cleanup() {
    pkill -P $$ -f qemu-system 2>/dev/null
    pkill -P $$ timeout 2>/dev/null
    [ -n "${NTBD:-}" ] && kill "$NTBD" 2>/dev/null
    rm -rf "$RUN"
}
trap 'harness_cleanup; exit 130' INT TERM
trap 'harness_cleanup' EXIT
