#!/bin/bash
# Builds a busybox-based initramfs for the guests.
# Kernel modules (NTB included) come from third_party/build/linux.
# Usage: scripts/mkinitramfs.sh   -> out/initramfs.cpio.gz
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KSRC="${KSRC:-$ROOT/third_party/src/linux-7.3.6}"
# KBUILD: kernel build to take modules from; INITRD_NAME: output name
KBUILD="${KBUILD:-$ROOT/third_party/build/linux}"
OUT="$ROOT/out"
INITRD_NAME="${INITRD_NAME:-initramfs.cpio.gz}"
STAGE="$OUT/${INITRD_NAME%%.cpio.gz}"
BUSYBOX="${BUSYBOX:-/bin/busybox}"

file "$BUSYBOX" | grep -q "statically linked" || {
    echo "a static busybox is required: $BUSYBOX" >&2; exit 1; }

rm -rf "$STAGE"
mkdir -p "$STAGE"/{bin,sbin,etc,proc,sys,dev,tmp,root,mnt,usr/bin,usr/sbin}

cp "$BUSYBOX" "$STAGE/bin/busybox"
for app in $("$BUSYBOX" --list); do
    [ "$app" = busybox ] || ln -sf busybox "$STAGE/bin/$app"
done

make -s -C "$KSRC" O="$KBUILD" INSTALL_MOD_PATH="$STAGE" INSTALL_MOD_STRIP=1 \
    modules_install

# bash (for kernel selftests) and its libraries, from the host
copy_with_libs() {
    local bin="$1" dst="$2"
    install -D -m 755 "$bin" "$STAGE$dst"
    for lib in $(ldd "$bin" | grep -oE '/[^ ]+\.so[^ ]*'); do
        install -D -m 755 "$lib" "$STAGE$lib"
    done
}
copy_with_libs /bin/bash /bin/bash
copy_with_libs /usr/bin/cmp /usr/local/bin/cmp   # GNU cmp (-n), selftest
copy_with_libs /usr/bin/kmod /usr/local/bin/kmod # modprobe -r behaviour, selftest
for t in modprobe rmmod insmod lsmod modinfo depmod; do ln -sf kmod "$STAGE/usr/local/bin/$t"; done

# Kernel NTB selftest script
# Two fixes (the source tree is not changed; see docs/UPSTREAM-NOTES.md):
# the MSI test reads the interrupt count once, right after a posted trigger
# write, so a late interrupt fails it (§6); and ntb_tool parses the
# peer_mw_trans address with "%llu", the selftest writes hex.
install -d "$STAGE/usr/share/ntb"
patch --quiet -o "$STAGE/usr/share/ntb/ntb_test.msiwait.sh" \
    "$KSRC/tools/testing/selftests/ntb/ntb_test.sh" \
    "$ROOT/upstream/ntb_test-msi-wait/fix.diff" ||
    { echo "could not apply the ntb_test.sh MSI fix" >&2; exit 1; }
chmod 755 "$STAGE/usr/share/ntb/ntb_test.msiwait.sh"
sed 's|write_file "\$MW_DMA_ADDR:|write_file "$((\$MW_DMA_ADDR)):|' \
    "$STAGE/usr/share/ntb/ntb_test.msiwait.sh" > "$STAGE/usr/share/ntb/ntb_test.sh"
chmod 755 "$STAGE/usr/share/ntb/ntb_test.sh"
# Unmodified copy; with ntb_test.msiwait.sh, to test the ntb_tool fix
# (tests/p5-selftest-fix.sh)
install -m 755 "$KSRC/tools/testing/selftests/ntb/ntb_test.sh" "$STAGE/usr/share/ntb/ntb_test.orig.sh"
[ "$(grep -c 'write_file "$(($MW_DMA_ADDR)):' "$STAGE/usr/share/ntb/ntb_test.sh")" = 2 ] ||
    { echo "could not apply the ntb_test.sh fix" >&2; exit 1; }

# Extra tools (if any): files in out/extra/ are copied to /usr/bin.
if [ -d "$OUT/extra" ]; then
    cp -a "$OUT/extra/." "$STAGE/usr/bin/"
fi

cat > "$STAGE/init" <<'EOF'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t debugfs debugfs /sys/kernel/debug
mkdir -p /dev/pts && mount -t devpts devpts /dev/pts

# Node name from the kernel command line: qntb.name=a
NAME=vm
for arg in $(cat /proc/cmdline); do
    case "$arg" in qntb.name=*) NAME="${arg#qntb.name=}" ;; esac
done
hostname "$NAME"
ip link set lo up

echo
echo "== qemu-ntb guest '$NAME' ($(uname -r))"
for d in /sys/bus/pci/devices/*; do
    drv=-; [ -e "$d/driver" ] && drv=$(basename "$(readlink "$d/driver")")
    echo "pci ${d##*/} $(cat "$d/vendor"):$(cat "$d/device") class=$(cat "$d/class") drv=$drv"
done
echo

# Shared directory (9p): out/share on the host
if grep -q qntbshare /sys/bus/virtio/drivers/9pnet_virtio/*/mount_tag 2>/dev/null; then
    mkdir -p /mnt/share && mount -t 9p -o trans=virtio qntbshare /mnt/share
fi

# Automatic test: qntb.autorun=<file> (path relative to the shared directory)
AUTORUN=
for arg in $(cat /proc/cmdline); do
    case "$arg" in qntb.autorun=*) AUTORUN="${arg#qntb.autorun=}" ;; esac
done
if [ -n "$AUTORUN" ] && [ -f "/mnt/share/$AUTORUN" ]; then
    echo "== autorun: $AUTORUN"
    sh "/mnt/share/$AUTORUN" "$NAME"
    echo "== autorun finished (exit $?)"
    poweroff -f
fi

# qntb.run=<path>: a script inside the initramfs (no 9p share needed)
RUNCMD=
for arg in $(cat /proc/cmdline); do
    case "$arg" in qntb.run=*) RUNCMD="${arg#qntb.run=}" ;; esac
done
if [ -n "$RUNCMD" ] && [ -x "$RUNCMD" ]; then
    "$RUNCMD" "$NAME"
fi

# Interactive setup: run qntb.setup=<file>, then open a shell
SETUP=
for arg in $(cat /proc/cmdline); do
    case "$arg" in qntb.setup=*) SETUP="${arg#qntb.setup=}" ;; esac
done
if [ -n "$SETUP" ] && [ -f "/mnt/share/$SETUP" ]; then
    sh "/mnt/share/$SETUP" "$NAME"
fi

exec setsid cttyhack sh -l
EOF
chmod +x "$STAGE/init"

cat > "$STAGE/etc/profile" <<'EOF'
export PS1='\h:\w# '
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
EOF

(cd "$STAGE" && find . -print0 | cpio --null -o -H newc --quiet) | gzip -9 > "$OUT/$INITRD_NAME"
echo "wrote $OUT/$INITRD_NAME ($(du -h "$OUT/$INITRD_NAME" | cut -f1))"
