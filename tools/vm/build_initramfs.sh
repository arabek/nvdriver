#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
OUT="$ROOT/target/vm"
FS="$OUT/root"
mkdir -p "$OUT"
# One build per output directory at a time, from the first change to the staging tree until the archive is
# published: the tree is shared between builds (and links in it are replaced), so an overlapping build could archive
# it half-updated. The lock is flock(2) on target/vm/.build.lock, taken through fd 9, which every staging command
# inherits: the kernel holds it while the shell or any command it started is alive and releases it when the last of
# them exits, so a killed build leaves nothing to clean up and its surviving staging work still excludes the next
# build (no PIDs, no stale state). flock -n is retried once a second (BusyBox flock has no -w) up to
# NV_RS_INITRAMFS_LOCK_WAIT seconds (default 600; tests shorten it); a build that gets no lock stages and
# publishes nothing. The lock file is never removed, and must not be removed or replaced by hand: a builder holding or
# waiting on the old file and one opening the new one would each get a lock. A waiter whose file was replaced anyway
# opens the current one and waits again.
if ! command -v flock >/dev/null 2>&1; then
    echo "error: flock (util-linux or BusyBox) is required to keep builds of $OUT apart" >&2
    exit 1
fi
trap 'exit 1' HUP INT TERM
exec 9>>"$OUT/.build.lock"
lock_wait=${NV_RS_INITRAMFS_LOCK_WAIT:-600}
lock_waited=0
while :; do
    if flock -n 9; then
        # the lock counts only on the file the path names now; otherwise the current file is opened and the wait
        # goes on, within the same bound
        if [ "/proc/$$/fd/9" -ef "$OUT/.build.lock" ]; then
            break
        fi
        exec 9>>"$OUT/.build.lock"
    fi
    if [ "$lock_waited" -ge "$lock_wait" ]; then
        echo "error: another build_initramfs.sh still holds $OUT/.build.lock after $lock_waited s" >&2
        exit 1
    fi
    sleep 1
    lock_waited=$((lock_waited + 1))
done

# A static busybox needs nothing else in the initramfs: prefer it when installed (Void: busybox-static installs
# /usr/bin/busybox.static next to the dynamic busybox).
BUSYBOX_BIN=${BUSYBOX:-$(command -v busybox.static 2>/dev/null || command -v busybox 2>/dev/null || echo /usr/bin/busybox)}
DRACUT_BIN=$(command -v dracut 2>/dev/null || true)

# The builder is the one the host's installkernel is configured to use. installkernel takes the first
# install.conf from $INSTALLKERNEL_CONF_ROOT, /etc/kernel, /run/kernel, /usr/local/lib/kernel, /usr/lib/kernel,
# then sources the drop-ins in filename order, first directory that has a name winning, so a drop-in can
# override the main file; initrd_generator is what selects the generator. A host configured with
# initrd_generator=none, as this one is, generates no initramfs at all, so only a busybox staging tree can be
# built there.
read_generator() {
    grep -E '^[[:space:]]*initrd_generator=' "$1" 2>/dev/null | tail -1 | cut -d= -f2- | tr -d '"'
}
conf_roots="${INSTALLKERNEL_CONF_ROOT:-} /etc/kernel /run/kernel /usr/local/lib/kernel /usr/lib/kernel"
initrd_generator=
for root in $conf_roots; do
    if [ -f "$root/install.conf" ]; then
        initrd_generator=$(read_generator "$root/install.conf")
        break
    fi
done
for name in $(for root in $conf_roots; do
    for dropin in "$root"/install.conf.d/*.conf; do
        [ -e "$dropin" ] && echo "${dropin##*/}"
    done
done | sort -Vu); do
    for root in $conf_roots; do
        if [ -e "$root/install.conf.d/$name" ]; then
            g=$(read_generator "$root/install.conf.d/$name")
            if [ -n "$g" ]; then
                initrd_generator=$g
            fi
            break
        fi
    done
done

if [ "$initrd_generator" = dracut ] && [ -n "$DRACUT_BIN" ]; then
    builder=dracut
elif [ -f "$BUSYBOX_BIN" ] && [ -r "$BUSYBOX_BIN" ]; then
    builder=busybox
elif [ -n "$DRACUT_BIN" ]; then
    builder=dracut
else
    # Exit 2 is the gate's SKIP status (tools/validate_all.sh): a host with neither builder cannot run the
    # guest tests, and that is not a regression.
    echo "error: no initramfs builder: installkernel's initrd_generator is ${initrd_generator:-unset}, busybox is not at $BUSYBOX_BIN (set BUSYBOX=...), and dracut is not installed" >&2
    exit 2
fi

# The staging tree outlives a build, so it belongs to whichever builder filled it: a tree left by the other
# builder would publish its content too (busybox applets inside a dracut archive, or dracut's binaries inside a
# busybox one). When the builder changes the tree is rebuilt from scratch; the same builder keeps what it
# staged. The stamp is outside the tree so it is not archived.
stamp="$OUT/.builder"
if [ -f "$stamp" ] && [ "$(cat "$stamp")" != "$builder" ]; then
    rm -rf "$FS"
fi
mkdir -p "$FS/bin" "$FS/dev" "$FS/proc" "$FS/sys" "$FS/tmp"
echo "$builder" > "$stamp"

# Library directories that are symlinks on the host are symlinks in the initramfs too. The guest has no
# ld.so.cache, so its dynamic loader looks only in its built-in directories: Void's glibc searches /usr/lib64/,
# which there is a link to /usr/lib, where ldd reports the libraries (with real directories the loader finds
# only itself and /init dies with "error while loading shared libraries"). Merged-/usr systems link /lib and
# /lib64 the same way. Links are made relative, so nothing written below the initramfs root leaves it.
# NV_RS_INITRAMFS_HOST_ROOT (tests only) inspects a fixture tree instead of /.
mirror_lib_dir_links() {
    m_root=$1
    m_host=${NV_RS_INITRAMFS_HOST_ROOT:-}
    for m_dir in lib lib64 lib32 usr/lib64 usr/lib32; do
        [ -L "$m_host/$m_dir" ] || continue
        m_target=$(readlink -f "$m_host/$m_dir") || continue
        m_target=${m_target#"$m_host"}
        case "$m_target" in /*) ;; *) continue ;; esac
        [ "$m_target" != "/$m_dir" ] || continue
        m_parent=$(dirname "/$m_dir")
        if [ "$m_parent" = / ]; then
            m_rel=${m_target#/}
        else
            m_rel=$(printf '%s' "$m_parent" | sed 's|/[^/]*|../|g')${m_target#/}
        fi
        if [ -L "$m_root/$m_dir" ] && [ "$(readlink "$m_root/$m_dir")" = "$m_rel" ]; then
            continue
        fi
        mkdir -p "$m_root$m_target" "$m_root$m_parent"
        rm -rf "$m_root/$m_dir"
        ln -s "$m_rel" "$m_root/$m_dir"
    done
}
# The staging tree outlives a build: a link mirrored by an earlier build whose host path is no longer a link would
# send later library copies through a stale alias. Such links go before anything is staged (only links: real
# directories are left alone), so the layout is the one a clean build of the current host gets.
drop_stale_lib_dir_links() {
    d_root=$1
    d_host=${NV_RS_INITRAMFS_HOST_ROOT:-}
    for d_dir in lib lib64 lib32 usr/lib64 usr/lib32; do
        if [ -L "$d_root/$d_dir" ] && [ ! -L "$d_host/$d_dir" ]; then
            rm -f "$d_root/$d_dir"
        fi
    done
}

# Copy the dynamic loader and shared libraries needed by a dynamically linked
# binary (e.g. distro busybox on Arch/CachyOS/Fedora without busybox-static).
# No-op for statically linked / non-dynamic executables; fails closed on ldd
# errors or missing shared libraries before publishing the archive.
stage_elf_deps() {
    bin=$1
    root=$2
    if ! command -v ldd >/dev/null 2>&1; then
        echo "error: ldd is required to stage executable dependencies" >&2
        return 1
    fi
    ldd_rc=0
    ldd_out=$(LC_ALL=C ldd "$bin" 2>&1) || ldd_rc=$?
    case "$ldd_out" in
        *"not found"*)
            echo "error: missing shared library for $bin:" >&2
            printf '%s\n' "$ldd_out" >&2
            return 1
            ;;
        *"not a dynamic executable"*|*"statically linked"*)
            return 0
            ;;
    esac
    if [ "$ldd_rc" -ne 0 ]; then
        echo "error: ldd failed for $bin (exit $ldd_rc):" >&2
        printf '%s\n' "$ldd_out" >&2
        return 1
    fi
    libs=$(printf '%s\n' "$ldd_out" | awk '{
        for (i = 1; i <= NF; i++) {
            if (substr($i, 1, 1) == "/") print $i;
        }
    }' | sort -u)
    [ -z "$libs" ] || mirror_lib_dir_links "$root"
    printf '%s\n' "$libs" | while IFS= read -r lib; do
        [ -n "$lib" ] || continue
        if [ ! -r "$lib" ]; then
            echo "error: unreadable shared library $lib required by $bin" >&2
            exit 1
        fi
        rel=${lib#/}
        mkdir -p "$root/$(dirname "$rel")"
        if [ -L "$lib" ]; then
            real=$(readlink -f "$lib")
            if [ -z "$real" ] || [ ! -r "$real" ]; then
                echo "error: broken symlink $lib required by $bin" >&2
                exit 1
            fi
            cp -L "$real" "$root/$rel"
        else
            cp "$lib" "$root/$rel"
        fi
    done
}

# dracut has no busybox: its archive carries the host shell, coreutils and kmod. Build it for the running
# kernel, then inject the harness on top, because the NV_RS_VM_* markers must come from this script's /init
# and not from dracut's own boot script. dracut's output is a cpio, compressed or not by its config, so the
# magic bytes decide how it is read. --force and --no-hostonly are the options this relies on; they were not
# verified against dracut's docs in this session (no network), and this path has not run on a host that has
# dracut installed.
stage_dracut_archive() {
    root=$1
    if ! command -v cpio >/dev/null 2>&1; then
        echo "error: cpio is required to inject the harness into the dracut archive" >&2
        return 1
    fi
    if [ "$(id -u)" -eq 0 ]; then
        dracut_run=$DRACUT_BIN
    else
        dracut_run="sudo -n $DRACUT_BIN"
    fi
    if ! $dracut_run --force --no-hostonly "$OUT/dracut.img" "$(uname -r)" >"$OUT/dracut.log" 2>&1; then
        echo "error: dracut failed (see $OUT/dracut.log)" >&2
        return 1
    fi
    case $(od -An -N2 -tx1 "$OUT/dracut.img" | tr -d ' \n') in
        1f8b) gzip -dc "$OUT/dracut.img" > "$OUT/dracut.cpio" ;;
        *)    cat "$OUT/dracut.img" > "$OUT/dracut.cpio" ;;
    esac
    ( cd "$root" && cpio -d -i < "$OUT/dracut.cpio" )
    rm -f "$OUT/dracut.cpio"
}

drop_stale_lib_dir_links "$FS"
if [ "$builder" = dracut ]; then
    stage_dracut_archive "$FS"
else
    cp "$BUSYBOX_BIN" "$FS/bin/busybox"
    stage_elf_deps "$BUSYBOX_BIN" "$FS"
fi
cp "$ROOT/target/vm-module/nv_rs_edu_test.ko" "$FS/test.ko"
cp "$ROOT/target/vm-module/rmapi_user_test" "$FS/rmapi_test"
stage_elf_deps "$FS/rmapi_test" "$FS"

# Kernel image: NV_RS_VMLINUZ if set, else the copy next to the modules (Arch family,
# world-readable), else /boot/vmlinuz-<release> directly if readable, else the kernel build tree's
# bzImage through the module tree's build symlink (this host installs to the ESP, which is root-only),
# else via sudo. QEMU loads a bzImage: the EFI stub keeps the legacy boot header.
if [ -n "${NV_RS_VMLINUZ:-}" ]; then cat "$NV_RS_VMLINUZ" > "$OUT/vmlinuz"
elif [ -r "/usr/lib/modules/$(uname -r)/vmlinuz" ]; then cat "/usr/lib/modules/$(uname -r)/vmlinuz" > "$OUT/vmlinuz"
elif [ -r "/boot/vmlinuz-$(uname -r)" ]; then cat "/boot/vmlinuz-$(uname -r)" > "$OUT/vmlinuz"
elif build_dir=$(readlink -f "/usr/lib/modules/$(uname -r)/build") && [ -r "$build_dir/arch/x86/boot/bzImage" ]; then cat "$build_dir/arch/x86/boot/bzImage" > "$OUT/vmlinuz"
else sudo -n cat "/boot/vmlinuz-$(uname -r)" > "$OUT/vmlinuz"; fi
if [ ! -e "$FS/dev/console" ]; then sudo -n mknod "$FS/dev/console" c 5 1; fi
if [ "$builder" = busybox ]; then
    cat > "$FS/init" <<'INIT'
#!/bin/busybox sh
/bin/busybox --install -s /bin
INIT
else
    # dracut's archive has the tools as real binaries, so there are no applets to install.
    cat > "$FS/init" <<'INIT'
#!/bin/sh
INIT
fi
cat >> "$FS/init" <<'INIT'
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
echo NV_RS_VM_START
for irq_mode in 2 4; do
    if [ "$irq_mode" -eq 2 ]; then
        set -- NVreg_EnableMSI=0 NVreg_RegistryDwords=EnableMSI=1
    else
        set -- NVreg_EnableMSI=1 'NVreg_RegistryDwordsPerDevice=pci=0000:00:01.0;EnableMSI=0'
    fi
    if insmod /test.ko irq_allowed=$irq_mode "$@"; then
        echo NV_RS_VM_MODULE_LOADED_$irq_mode
        # RM API control and device nodes from userspace (tests/vm/rmapi_user_test.c).
        /rmapi_test || echo NV_RS_VM_RMAPI_FAIL exit $?
        if rmmod nv_rs_edu_test; then echo NV_RS_VM_CLEAN_UNLOAD_$irq_mode; else echo NV_RS_VM_UNLOAD_FAIL_$irq_mode; fi
    else
        echo NV_RS_VM_MODULE_FAIL_$irq_mode
    fi
done
sync
# Some busybox builds (Void Linux's, static and dynamic) have no poweroff applet: power off through the kernel
# instead, and keep init alive while it happens (an exiting init panics the guest, which fails the run). A request
# that cannot be made, or a guest still running 10 s after it, is reported (NV_RS_VM_FAIL fails the run) and init
# exits: the panic ends the guest at once (panic=-1, QEMU -no-reboot) instead of at the launcher's timeout.
if poweroff -f 2>/dev/null || echo o > /proc/sysrq-trigger; then
    i=0
    while [ "$i" -lt 10 ]; do sleep 1; i=$((i + 1)); done
    echo "NV_RS_VM_FAIL_POWEROFF: guest still running 10 s after the power-off request"
else
    echo "NV_RS_VM_FAIL_POWEROFF: no poweroff applet and /proc/sysrq-trigger not writable"
fi
INIT
chmod +x "$FS/init"
# Check each writer before publishing the archive. A POSIX pipeline only
# returns the last command's status, so gzip can hide a failed archive build.
stage=$(mktemp -d "$OUT/.initramfs.XXXXXXXX")
trap 'rm -f "$stage/files" "$stage/archive" "$stage/archive.gz"; rmdir "$stage"' 0
(
    cd "$FS"
    find . -print0 > "$stage/files"
    cpio --null -o -H newc < "$stage/files" > "$stage/archive"
)
gzip -n -1 < "$stage/archive" > "$stage/archive.gz"
mv "$stage/archive.gz" "$OUT/initramfs.cpio.gz"
