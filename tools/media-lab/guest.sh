#!/bin/sh
# User-mode TCG only. Build a disposable initramfs with no disks or NIC.
set -eu
kernel=$(realpath "$1")
release=$2
test -r "$kernel"
test -x out/vivid-lab
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
root=$work/root
mkdir -p "$root"/bin "$root"/dev "$root"/proc "$root"/sys "$root"/tmp
cp /bin/busybox "$root"/bin/
cp out/vivid-lab "$root"/
cat > "$root/init" <<'GUEST'
#!/bin/busybox sh
[ "$$" = 1 ] || exit 2
/bin/busybox mount -t devtmpfs none /dev
exec >/dev/console 2>&1
/bin/busybox mount -t proc none /proc
/bin/busybox mount -t sysfs none /sys
/bin/busybox uname -sr
GUEST
modprobe -S "$release" --show-depends vivid > "$work/list"
while read -r action ko rest; do
    test "$action" = insmod
    name=$(basename "$ko")
    case "$name" in
        *.ko) cp "$ko" "$root/" ;;
        *) echo "need uncompressed modules" >&2; exit 1 ;;
    esac
    args=
    if [ "$name" = vivid.ko ]; then
        args='multiplanar=2 node_types=1 num_inputs=1 input_types=2 ccs_cap_mode=7'
    fi
    echo "/bin/busybox insmod /$name $args || /bin/busybox poweroff -f" >> "$root/init"
done < "$work/list"
cat >> "$root/init" <<'GUEST'
/bin/busybox cat /sys/class/video4linux/video0/name
/vivid-lab --vivid /dev/video0 0
echo "VIVID_RESULT=$?"
/bin/busybox poweroff -f
GUEST
chmod 755 "$root/init"
(cd "$root" && find . | cpio -o -H newc --quiet) > "$work/ram"
timeout 150 qemu-system-x86_64 -accel tcg -smp 1 -m 512 -nodefaults \
    -no-reboot -display none -serial stdio -nic none -kernel "$kernel" \
    -initrd "$work/ram" -append 'console=ttyS0 quiet panic=1' >"$work/console" 2>&1 ||
    { cat "$work/console"; exit 1; }
tr -d '\r' < "$work/console"
grep -q '^VIVID_RESULT=0' "$work/console"
