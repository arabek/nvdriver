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

# Resolve the selected MOK certificate (matching tools/sign_modules.sh)
SELECTED_MOK_CERT="${MOK_CERT:-}"
if [ -z "${SELECTED_MOK_CERT}" ]; then
    if [ -r /var/lib/shim-signed/mok/MOK.der ]; then
        SELECTED_MOK_CERT="/var/lib/shim-signed/mok/MOK.der"
    elif [ -r /var/lib/dkms/mok.pub ]; then
        SELECTED_MOK_CERT="/var/lib/dkms/mok.pub"
    fi
fi

EXPECTED_SIGNER=""
if [ -n "${SELECTED_MOK_CERT}" ] && [ -r "${SELECTED_MOK_CERT}" ] && command -v openssl >/dev/null 2>&1; then
    EXPECTED_SIGNER="$(
        { openssl x509 -inform DER -in "${SELECTED_MOK_CERT}" -noout -subject -nameopt RFC2253 2>/dev/null \
          || openssl x509 -inform PEM -in "${SELECTED_MOK_CERT}" -noout -subject -nameopt RFC2253 2>/dev/null; } \
        | sed -n 's/.*CN=\([^,]*\).*/\1/p' | head -n 1
    )"
fi

module_matches_mok() {
    local ko="$1"
    local sig_id signer
    sig_id="$(modinfo -F sig_id "${ko}" 2>/dev/null || true)"
    signer="$(modinfo -F signer "${ko}" 2>/dev/null || true)"
    [ -n "${sig_id}" ] && [ -n "${EXPECTED_SIGNER}" ] && [ "${signer}" = "${EXPECTED_SIGNER}" ]
}

# Install freshly built & signed modules from repo if present, and ensure
# required Stage 1 modules match the selected MOK before teardown.
SIGN_TARGETS=()
for pair in \
    "${REPO_ROOT}/kernel-open/nvidia_rs.ko:${MOD_DIR}/nvidia_rs.ko" \
    "${REPO_ROOT}/kernel-open/modeset_bridge/nvidia_rs_modeset_bridge.ko:${MOD_DIR}/nvidia_rs_modeset_bridge.ko"; do
    repo_ko="${pair%%:*}"
    inst_ko="${pair#*:}"
    if [ -f "${repo_ko}" ]; then
        if ! module_matches_mok "${repo_ko}"; then
            SIGN_TARGETS+=("${repo_ko}")
        fi
    elif [ -f "${inst_ko}" ]; then
        if ! module_matches_mok "${inst_ko}"; then
            SIGN_TARGETS+=("${inst_ko}")
        fi
    else
        echo "error: required module not found in repo or ${MOD_DIR}: $(basename "${inst_ko}")" >&2
        exit 1
    fi
done
if [ "${#SIGN_TARGETS[@]}" -gt 0 ]; then
    echo "=== Signing required Stage 1 modules ==="
    bash "${REPO_ROOT}/tools/sign_modules.sh" "${SIGN_TARGETS[@]}"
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

GDM_WAS_ACTIVE=0
if systemctl is-active --quiet gdm3; then
    GDM_WAS_ACTIVE=1
fi

restore_module() {
    local mod="$1"
    case "${mod}" in
        nvidia_rs_modeset_bridge)
            insmod "${MOD_DIR}/nvidia_rs_modeset_bridge.ko" || true
            ;;
        nvidia_modeset)
            insmod "${STOCK_DIR}/nvidia-modeset.ko" || true
            if [ ! -e /dev/nvidia-modeset ]; then
                mknod -m 0666 /dev/nvidia-modeset c 195 254 || true
            else
                chmod 0666 /dev/nvidia-modeset || true
            fi
            ;;
        nvidia_drm)
            insmod "${STOCK_DIR}/nvidia-drm.ko" modeset=1 || true
            ;;
        nvidia_rs_modeset)
            insmod "${MOD_DIR}/nvidia_rs_modeset.ko" || true
            if [ -e /dev/nvidia-rs-modeset ] && [ ! -e /dev/nvidia-modeset ]; then
                ln -sf nvidia-rs-modeset /dev/nvidia-modeset || true
            fi
            ;;
        nvidia_rs_drm)
            insmod "${MOD_DIR}/nvidia_rs_drm.ko" modeset=1 compat_drm_name=1 || true
            ;;
    esac
}

rollback_teardown() {
    local reason="$1"
    echo "error: teardown failed (${reason}); restoring removed modules..." >&2
    if [ "${UNBOUND_NVIDIA_RS}" -eq 1 ] && [ ! -e "/sys/bus/pci/drivers/nvidia_rs/${PCI_BDF}" ]; then
        echo "${PCI_BDF}" > /sys/bus/pci/drivers/nvidia_rs/bind 2>/dev/null || true
    fi
    local i
    for (( i=${#REMOVED_MODS[@]}-1; i>=0; i-- )); do
        echo "  restoring ${REMOVED_MODS[$i]}" >&2
        restore_module "${REMOVED_MODS[$i]}"
    done
    if [ "${GDM_WAS_ACTIVE}" -eq 1 ]; then
        echo "  restarting gdm3" >&2
        systemctl start gdm3 || true
    fi
    exit 1
}

echo "=== 1. Stopping gdm3 ==="
systemctl stop gdm3 || true

# Give GUI apps a few seconds to release /dev/dri/* and /dev/nvidia*
for _ in $(seq 1 20); do
    if ! lsof /dev/dri/card0 /dev/dri/renderD128 /dev/nvidiactl /dev/nvidia0 /dev/nvidia-modeset >/dev/null 2>&1; then
        break
    fi
    sleep 0.5
done

REMOVED_MODS=()
UNBOUND_NVIDIA_RS=0
echo "=== 2. Unloading Stage 1/2 modules ==="
for mod in nvidia_rs_drm nvidia_rs_modeset nvidia_drm nvidia_modeset nvidia_rs_modeset_bridge; do
    if lsmod | awk '{print $1}' | grep -qx "${mod}"; then
        if ! rmmod "${mod}"; then
            rollback_teardown "rmmod ${mod}"
        fi
        REMOVED_MODS+=("${mod}")
    fi
done

if [ -e "/sys/bus/pci/drivers/nvidia_rs/${PCI_BDF}" ]; then
    if ! echo "${PCI_BDF}" > /sys/bus/pci/drivers/nvidia_rs/unbind; then
        rollback_teardown "unbind ${PCI_BDF}"
    fi
    UNBOUND_NVIDIA_RS=1
fi

if lsmod | awk '{print $1}' | grep -qx "nvidia_rs"; then
    if ! rmmod nvidia_rs; then
        rollback_teardown "rmmod nvidia_rs"
    fi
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
