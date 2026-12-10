#!/usr/bin/env bash
# Bind-mount nvidia_rs device nodes onto standard /dev/nvidia* paths so
# unmodified CUDA/NVML userspace tools (nvidia-smi, btop, llama.cpp, PyTorch)
# work system-wide without a per-process mount namespace.
#
# Refuses to run while stock nvidia.ko is loaded (safe for Dual-GPU hosts).
set -euo pipefail

usage() {
    echo "Usage: $0 [--bind|--unbind|-h|--help]"
    echo "Default: --bind."
}

if [ "$#" -gt 1 ]; then
    usage >&2
    exit 2
fi

MODE="${1---bind}"
# nvidia_rs publishes /sys/module/nvidia and /sys/module/nvidia_uvm as links to its own module
# (kernel-open/nvidia/rmapi_node.c, uvm_node.c); CUDA reads those names, so the links stay. A stock
# module shows up as a real directory, so only a directory means the stock driver is resident.
SYSFS_MODULES="${SYSFS_MODULES:-/sys/module}"
stock_resident() { [ -e "$SYSFS_MODULES/$1" ] && [ ! -L "$SYSFS_MODULES/$1" ]; }
case "$MODE" in
    --bind|--unbind) ;;
    -h|--help)
        usage
        exit 0
        ;;
    *)
        usage >&2
        exit 2
        ;;
esac

bind_one() {
    local src="$1"
    local dst="$2"
    [ -c "$src" ] || return 0
    local src_dev
    src_dev=$(stat -Lc '%t:%T' "$src")
    if [ -L "$dst" ]; then
        # Always replace symlinks with real bind mounts: nvidia-ctk cdi generate skips symlinks (#158).
        rm -f "$dst"
    fi
    if mountpoint -q "$dst" 2>/dev/null; then
        local dst_dev
        dst_dev=$(stat -Lc '%t:%T' "$dst" 2>/dev/null || true)
        if [ "$dst_dev" = "$src_dev" ]; then
            return 0
        fi
        umount "$dst"
    fi
    local created_stub=0
    if [ ! -e "$dst" ]; then
        touch "$dst"
        created_stub=1
    fi
    if ! mount --bind "$src" "$dst"; then
        if [ "$created_stub" -eq 1 ]; then
            rm -f "$dst"
        fi
        return 1
    fi
}

unbind_one() {
    local dst="$1"
    if mountpoint -q "$dst" 2>/dev/null; then
        umount "$dst"
    fi
    # Clean up empty regular-file stub created by bind_one even if already unmounted
    # (never delete real char device nodes, symlinks, or non-empty files).
    if [ ! -L "$dst" ] && [ -f "$dst" ] && [ ! -s "$dst" ]; then
        rm -f "$dst"
    fi
}

case "$MODE" in
    --bind)
        if stock_resident nvidia || stock_resident nvidia_uvm || stock_resident nvidia_drm; then
            echo "ABORT: stock NVIDIA kernel module (nvidia/nvidia_uvm/nvidia_drm) is loaded; refusing to overwrite /dev/nvidia*." >&2
            exit 1
        fi
        if [ ! -c /dev/nvidia-rs-rmapi-ctl ]; then
            echo "ABORT: /dev/nvidia-rs-rmapi-ctl not found (is nvidia_rs loaded?)." >&2
            exit 1
        fi
        # When nvidia_rs registered major 195 directly (stock nvidia.ko unloaded),
        # /dev/nvidiactl (195:255) and /dev/nvidia0 (195:0) already route to nvidia_rs;
        # do not shadow them with misc (major 10) nodes because libnvidia-ml checks major==195.
        if grep -qE '^\s*195\s+(nvidia-ctl|nvidiactl)$' /proc/devices 2>/dev/null; then
            if [ -L /dev/nvidiactl ] || [ ! -c /dev/nvidiactl ] || [ "$(stat -Lc '%t:%T' /dev/nvidiactl 2>/dev/null || true)" != "c3:ff" ]; then
                if mountpoint -q /dev/nvidiactl 2>/dev/null; then
                    umount /dev/nvidiactl
                fi
                rm -f /dev/nvidiactl
                mknod -m 666 /dev/nvidiactl c 195 255
            fi
        else
            bind_one /dev/nvidia-rs-rmapi-ctl /dev/nvidiactl
        fi
        if grep -qE '^\s*195\s+(nvidia-ctl|nvidiactl)$' /proc/devices 2>/dev/null &&
           grep -qE '^\s*195\s+(nvidia-gpu|nvidia)$' /proc/devices 2>/dev/null; then
            for src in /dev/nvidia-rs-rmapi-gpu[0-9]*; do
                [ -c "$src" ] || continue
                idx="${src#/dev/nvidia-rs-rmapi-gpu}"
                hex_idx=$(printf '%x' "$idx")
                dst="/dev/nvidia${idx}"
                if [ -L "$dst" ] || [ ! -c "$dst" ] || [ "$(stat -Lc '%t:%T' "$dst" 2>/dev/null || true)" != "c3:${hex_idx}" ]; then
                    if mountpoint -q "$dst" 2>/dev/null; then
                        umount "$dst"
                    fi
                    rm -f "$dst"
                    mknod -m 666 "$dst" c 195 "$idx"
                fi
            done
        else
            for src in /dev/nvidia-rs-rmapi-gpu[0-9]*; do
                [ -c "$src" ] || continue
                idx="${src#/dev/nvidia-rs-rmapi-gpu}"
                bind_one "$src" "/dev/nvidia${idx}"
            done
        fi
        bind_one /dev/nvidia-rs-uvm /dev/nvidia-uvm
        if [ -c /dev/nvidia-rs-modeset ] && ! stock_resident nvidia_modeset; then
            bind_one /dev/nvidia-rs-modeset /dev/nvidia-modeset
        fi
        caps_major=$(awk '/^Character devices:/{c=1;next} /^Block devices:/{c=0} c && $2 == "nvidia-caps" { print $1; exit }' /proc/devices 2>/dev/null || true)
        if [ -n "$caps_major" ]; then
            mkdir -p -m 755 /dev/nvidia-caps
            # Each capability entry publishes its own minor and the mode its node must have
            # (/proc/driver/nvidia/capabilities/...): mig/config 256 (0400), mig/monitor 292
            # (0444), fabric-imex-mgmt 256 (0400). The mode is what decides who may open the node,
            # and the SMC session classes validate the descriptor against the entry they name, not
            # the caller's administrator status, so a blanket 444 would give anyone the config
            # capability the stock driver reserves to root. mknod reads its mode as octal, so the
            # decimal number the driver reports is printed in octal here.
            for entry in /proc/driver/nvidia/capabilities/mig/config \
                /proc/driver/nvidia/capabilities/mig/monitor \
                /proc/driver/nvidia/capabilities/fabric-imex-mgmt; do
                [ -f "$entry" ] || continue
                minor=$(awk '/^DeviceFileMinor:/{print $2; exit}' "$entry")
                mode=$(awk '/^DeviceFileMode:/{print $2; exit}' "$entry")
                modify=$(awk '/^DeviceFileModify:/{print $2; exit}' "$entry")
                [ -n "$minor" ] && [ -n "$mode" ] && [ -n "$modify" ] || continue
                # Stock's helper only manages a node when the entry says so: the capability driver
                # reports DeviceFileModify per entry, which is the per-device override of the
                # ModifyDeviceFiles option (nv-reg.h "Option: ModifyDeviceFiles").
                [ "$modify" = "1" ] || continue
                mode_oct=$(printf '%o' "$mode")
                cap_node="/dev/nvidia-caps/nvidia-cap${minor}"
                if [ -L "$cap_node" ] || { [ -e "$cap_node" ] && [ ! -c "$cap_node" ]; }; then
                    rm -f "$cap_node"
                fi
                if [ -c "$cap_node" ]; then
                    cur_dev=$(stat -Lc '%t:%T' "$cap_node" 2>/dev/null || true)
                    want_dev=$(printf '%x:%x' "$caps_major" "$minor")
                    if [ "$cur_dev" != "$want_dev" ]; then
                        rm -f "$cap_node"
                    fi
                fi
                if [ ! -c "$cap_node" ]; then
                    mknod -m "$mode_oct" "$cap_node" c "$caps_major" "$minor"
                elif [ "$(stat -Lc '%a' "$cap_node")" != "$mode_oct" ]; then
                    chmod "$mode_oct" "$cap_node"
                fi
            done
        fi
        ;;
    --unbind)
        for dst in /dev/nvidiactl /dev/nvidia-uvm /dev/nvidia-modeset /dev/nvidia[0-9]*; do
            [ -e "$dst" ] || continue
            unbind_one "$dst"
        done
        if ! stock_resident nvidia && [ -d /dev/nvidia-caps ]; then
            for cap_node in /dev/nvidia-caps/nvidia-cap*; do
                [ -c "$cap_node" ] && rm -f "$cap_node"
            done
            rmdir /dev/nvidia-caps 2>/dev/null || true
        fi
        ;;
esac
