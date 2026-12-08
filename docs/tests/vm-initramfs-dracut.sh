#!/bin/sh
# What it verifies: tools/vm/build_initramfs.sh chooses its builder from the host's installkernel
# configuration (initrd_generator, with installkernel's own file precedence), and that the archive it publishes
# carries the builder's content with the harness's own /init. dracut is not installed on this host, so a fake
# dracut that writes an uncompressed newc cpio stands in for it, and a plain file stands in for busybox: the
# build only copies them and runs ldd on them. The fixture conf root is read through INSTALLKERNEL_CONF_ROOT,
# which installkernel itself honours. The build publishes into target/vm, so each arm's archive is read back
# from there; only the archive listing and /init are read, because a full extract would have to recreate
# dev/console, which a non-root harness cannot mknod.
# Run: sh docs/tests/vm-initramfs-dracut.sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
FIX=$ROOT/tmp/initramfs-dracut
OUT=$ROOT/target/vm
BUILD=$ROOT/tools/vm/build_initramfs.sh
rm -rf "$FIX"
# Start from a clean staging tree and no builder stamp, so the first arm measures a first build rather than
# whatever an earlier run left in target/vm/root.
rm -rf "$OUT/root" "$OUT/.builder"
mkdir -p "$FIX/bin" "$FIX/conf/install.conf.d" "$FIX/conf-none"

# install.conf says none; the drop-in overrides it, which is the precedence installkernel uses.
echo 'initrd_generator=none' > "$FIX/conf/install.conf"
echo 'initrd_generator="dracut"' > "$FIX/conf/install.conf.d/10-override.conf"

# A conf root with no override: the no-builder path must report it and exit 2 (the gate's SKIP status).
echo 'initrd_generator=none' > "$FIX/conf-none/install.conf"

# Stand-in for dracut. dracut takes its options before the output file, so the archive path is the first
# non-option argument. Everything it writes stays under the project.
cat > "$FIX/bin/dracut" <<'FAKE'
#!/bin/sh
out=
for arg in "$@"; do
    case "$arg" in -*) continue ;; esac
    out=$arg
    break
done
[ -n "$out" ] || { echo "fake dracut: no output file in: $*" >&2; exit 1; }
stage=$(mktemp -d "$(dirname "$out")/.fixture.XXXXXXXX")
mkdir -p "$stage/bin" "$stage/proc" "$stage/sys" "$stage/dev"
echo fake-shell > "$stage/bin/sh"
echo fake-insmod > "$stage/bin/insmod"
echo dracut-boot-script > "$stage/init"
printf '%s\n' "$@" > "$(dirname "$out")/dracut-args.txt"
( cd "$stage" && find . -print0 | cpio --null -o -H newc ) > "$out"
FAKE
chmod +x "$FIX/bin/dracut"
echo fake-busybox > "$FIX/bin/busybox"
printf 'fixture kernel image\n' > "$FIX/vmlinuz"

# read_init <list-file>: member listing of the published archive, and its /init, in a fresh directory.
read_init() {
    rm -rf "$FIX/check"; mkdir -p "$FIX/check"
    gzip -dc "$OUT/initramfs.cpio.gz" | cpio -t >"$FIX/$1" 2>/dev/null
    ( cd "$FIX/check" && gzip -dc "$OUT/initramfs.cpio.gz" | cpio -i -u init >/dev/null )
    head -1 "$FIX/check/init"
}

echo "== dracut path (drop-in overrides initrd_generator=none)"
PATH="$FIX/bin:$PATH" INSTALLKERNEL_CONF_ROOT="$FIX/conf" NV_RS_VMLINUZ="$FIX/vmlinuz" sh "$BUILD"
first=$(read_init list1.txt)
[ "$first" = '#!/bin/sh' ] || { echo "FAIL: /init starts with $first, not #!/bin/sh"; exit 1; }
grep -q NV_RS_VM_START "$FIX/check/init" || { echo "FAIL: /init has no marker"; exit 1; }
for want in bin/sh bin/insmod init test.ko rmapi_test; do
    grep -qx "$want" "$FIX/list1.txt" || { echo "FAIL: $want is not in the published archive"; exit 1; } done
if grep -qx 'bin/busybox' "$FIX/list1.txt"; then echo "FAIL: busybox staged on the dracut path"; exit 1; fi
echo "dracut args: $(tr '\n' ' ' < "$OUT/dracut-args.txt")"
echo "members: $(grep -c . "$FIX/list1.txt")  init first line: $first"

echo "== busybox wins when the generator is not dracut"
INSTALLKERNEL_CONF_ROOT="$FIX/conf-none" NV_RS_VMLINUZ="$FIX/vmlinuz" BUSYBOX="$FIX/bin/busybox" sh "$BUILD"
first=$(read_init list2.txt)
[ "$first" = '#!/bin/busybox sh' ] || { echo "FAIL: /init starts with $first, not #!/bin/busybox sh"; exit 1; }
grep -qx 'bin/busybox' "$FIX/list2.txt" || { echo "FAIL: busybox not staged on the busybox path"; exit 1; }
if grep -qx 'bin/sh' "$FIX/list2.txt"; then echo "FAIL: dracut content staged on the busybox path"; exit 1; fi
echo "members: $(grep -c . "$FIX/list2.txt")  init first line: $first"

echo "== a configured dracut generator beats an installed busybox"
PATH="$FIX/bin:$PATH" INSTALLKERNEL_CONF_ROOT="$FIX/conf" NV_RS_VMLINUZ="$FIX/vmlinuz" BUSYBOX="$FIX/bin/busybox" sh "$BUILD"
first=$(read_init list3.txt)
if grep -qx 'bin/busybox' "$FIX/list3.txt"; then echo "FAIL: busybox staged when the generator is dracut"; exit 1; fi
grep -qx 'bin/sh' "$FIX/list3.txt" || { echo "FAIL: dracut content not staged"; exit 1; }
echo "members: $(grep -c . "$FIX/list3.txt")  init first line: $first"

echo "== no-builder path (no dracut in PATH, generator none)"
INSTALLKERNEL_CONF_ROOT="$FIX/conf-none" NV_RS_VMLINUZ="$FIX/vmlinuz" BUSYBOX="$FIX/no-busybox" \
    sh "$BUILD" >"$FIX/skip.log" 2>&1 && rc=0 || rc=$?
echo "exit: $rc"
cat "$FIX/skip.log"
[ "$rc" -eq 2 ] || { echo "FAIL: expected exit 2 (the gate's SKIP status)"; exit 1; }
echo "ok"
