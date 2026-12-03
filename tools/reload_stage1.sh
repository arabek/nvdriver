#!/usr/bin/env bash
# Safely reload Stage 1 live desktop stack:
#   nvidia_rs.ko + nvidia_rs_modeset_bridge.ko + stock nvidia-modeset.ko + stock nvidia-drm.ko
# Run from an SSH session (stopping gdm3 ends any active graphical session).
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "error: run with sudo: sudo bash $0" >&2
    exit 1
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KVER="$(uname -r)"
MOD_DIR="/lib/modules/${KVER}/updates/nvidia-rs"
STOCK_DIR="/lib/modules/${KVER}/kernel/nvidia-580-open"
PCI_BDF="${NV_RS_PCI_TARGET:-0000:01:00.0}"
DRIVER_VER="${NV_RS_DRIVER_VERSION:-$(modinfo -F version "${STOCK_DIR}/nvidia-modeset.ko" 2>/dev/null || echo 580.178.04)}"

# Pre-flight health check (allow nvidia_rs_rt* normally parked in nv_rs_runtime_park_wait)
STUCK_NV="$(ps -eo pid,stat,comm,wchan:32 | awk '$2 ~ /^D/ && ($3 ~ /nv_open_q|nvidia/) && !($3 ~ /^nvidia_rs_rt/ && $4 == "nv_rs_runtime_park_wait")')"
if [ -n "${STUCK_NV}" ]; then
    echo "error: found uninterruptible (D-state) nvidia process; refusing to reload" >&2
    echo "${STUCK_NV}" >&2
    exit 1
fi

# Install freshly built & signed modules from repo if present and newer
NEED_SIGN=0
for ko in \
    "${REPO_ROOT}/kernel-open/nvidia_rs.ko" \
    "${REPO_ROOT}/kernel-open/modeset_bridge/nvidia_rs_modeset_bridge.ko"; do
    if [ -f "${ko}" ] && ! modinfo -F sig_id "${ko}" 2>/dev/null | grep -q .; then
        NEED_SIGN=1
    fi
done
if [ "${NEED_SIGN}" -ne 0 ]; then
    echo "=== Signing repo modules ==="
    bash "${REPO_ROOT}/tools/sign_modules.sh"
fi
if [ -f "${REPO_ROOT}/kernel-open/nvidia_rs.ko" ]; then
    install -d -m 0755 "${MOD_DIR}"
    install -m 0644 "${REPO_ROOT}/kernel-open/nvidia_rs.ko" "${MOD_DIR}/nvidia_rs.ko"
fi
if [ -f "${REPO_ROOT}/kernel-open/modeset_bridge/nvidia_rs_modeset_bridge.ko" ]; then
    install -d -m 0755 "${MOD_DIR}"
    install -m 0644 "${REPO_ROOT}/kernel-open/modeset_bridge/nvidia_rs_modeset_bridge.ko" \
        "${MOD_DIR}/nvidia_rs_modeset_bridge.ko"
fi

echo "=== 1. Stopping gdm3 ==="
systemctl stop gdm3 || true

# Give GUI apps a few seconds to release /dev/dri/* and /dev/nvidia*
for _ in $(seq 1 20); do
    if ! lsof /dev/dri/card0 /dev/dri/renderD128 /dev/nvidiactl /dev/nvidia0 /dev/nvidia-modeset >/dev/null 2>&1; then
        break
    fi
    sleep 0.5
done

echo "=== 2. Unloading Stage 1/2 modules ==="
for mod in nvidia_rs_drm nvidia_rs_modeset nvidia_drm nvidia_modeset nvidia_rs_modeset_bridge; do
    if lsmod | awk '{print $1}' | grep -qx "${mod}"; then
        rmmod "${mod}"
    fi
done

if [ -e "/sys/bus/pci/drivers/nvidia_rs/${PCI_BDF}" ]; then
    echo "${PCI_BDF}" > /sys/bus/pci/drivers/nvidia_rs/unbind
fi

if lsmod | awk '{print $1}' | grep -qx "nvidia_rs"; then
    rmmod nvidia_rs
fi

echo "=== 3. Loading Stage 1 modules ==="
mkdir -p /run/modprobe.d
cat > /run/modprobe.d/nvidia-rs-mask.conf <<'MASK'
install nvidia /bin/true
install nvidia_uvm /bin/true
MASK

modprobe drm_ttm_helper || true
modprobe video || true

insmod "${MOD_DIR}/nvidia_rs.ko" \
    compat_chardev_major=1 \
    pci_target="${PCI_BDF}" \
    runtime_engines=1 \
    gsp_abi=580 \
    driver_version="${DRIVER_VER}"

if [ ! -e "/sys/bus/pci/drivers/nvidia_rs/${PCI_BDF}" ]; then
    echo "${PCI_BDF}" > /sys/bus/pci/drivers/nvidia_rs/bind 2>/dev/null || true
fi
if [ ! -e "/sys/bus/pci/drivers/nvidia_rs/${PCI_BDF}" ]; then
    echo "error: failed to bind ${PCI_BDF} to nvidia_rs" >&2
    exit 1
fi

chmod 0666 /dev/nvidiactl /dev/nvidia0 2>/dev/null || true
if [ -e /dev/nvidia-rs-uvm ] && [ ! -e /dev/nvidia-uvm ]; then
    ln -sf nvidia-rs-uvm /dev/nvidia-uvm
fi

insmod "${MOD_DIR}/nvidia_rs_modeset_bridge.ko"
insmod "${STOCK_DIR}/nvidia-modeset.ko"
if [ ! -e /dev/nvidia-modeset ]; then
    mknod -m 0666 /dev/nvidia-modeset c 195 254
else
    chmod 0666 /dev/nvidia-modeset
fi
insmod "${STOCK_DIR}/nvidia-drm.ko" modeset=1

udevadm trigger --subsystem-match=drm --action=add || true
udevadm trigger --subsystem-match=misc --action=add || true
udevadm settle --timeout=10 || true

echo "=== 4. Starting gdm3 ==="
systemctl start gdm3

echo "=== Loaded modules ==="
lsmod | grep -iE 'nvidia|drm'
echo "=== Reload complete ==="
