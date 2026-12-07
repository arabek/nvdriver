#!/bin/bash
# Build, sign (when Secure Boot needs it), install and reload nvdriver
# (standalone nvidia_rs.ko + nvidia_rs_modeset.ko + nvidia_rs_drm.ko, plus
# optional UVM/modeset bridge modules).
#
# Order matters: build first, so a build failure leaves the running driver
# untouched; unload only once there is something to install; never report
# success while the old modules are still loaded.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"

RUNNING_KREL=$(uname -r)
KREL=${KREL:-$RUNNING_KREL}
if [[ "$KREL" != "$RUNNING_KREL" ]]; then
  printf 'KREL=%s does not match running kernel %s. Use make modules_install with KERNEL_UNAME and INSTALL_MOD_PATH to stage for another kernel.\n' "$KREL" "$RUNNING_KREL" >&2
  exit 2
fi
SIGN_FILE=/lib/modules/$KREL/build/scripts/sign-file
MOK_PRIV=${MOK_PRIV:-/var/lib/shim-signed/mok/MOK.priv}
MOK_DER=${MOK_DER:-/var/lib/shim-signed/mok/MOK.der}
INSTALL_DIR=/lib/modules/$KREL/updates/nvdriver
STANDALONE_DESKTOP=${STANDALONE_DESKTOP:-1}
LOAD_DESKTOP_KMS=${LOAD_DESKTOP_KMS:-$STANDALONE_DESKTOP}
BUILD_BRIDGES=${BUILD_BRIDGES:-1}
BIND_DEV_NODES=${BIND_DEV_NODES:-1}
CONFIGURE_MODPROBE=${CONFIGURE_MODPROBE:-1}
CONFIGURE_UDEV=${CONFIGURE_UDEV:-1}
# Keep stock NVIDIA modules loaded by default when the user opted into side-by-side mode
# (BIND_DEV_NODES=0 CONFIGURE_MODPROBE=0) so another GPU retains its stock driver.
if [ -z "${UNLOAD_STOCK+x}" ]; then
  if [ "$BIND_DEV_NODES" = "0" ] && [ "$CONFIGURE_MODPROBE" = "0" ]; then
    UNLOAD_STOCK=0
  else
    UNLOAD_STOCK=1
  fi
fi
EXTRACT_FIRMWARE=${EXTRACT_FIRMWARE:-1}
MODPROBE_ARGS=${MODPROBE_ARGS:-"runtime_engines=1 pci_target=*"}
# Base NVIDIA driver release this install is being run against. The reference data the tools
# carry is 580.178.04; the driver profiles and the GSP-RM lookup also support 620.x, so the
# base is detected rather than assumed: NV_BASE_VERSION wins, then the loaded stock module,
# then the installed source tree, then the reference release.
# nvidia_rs.ko publishes /sys/module/nvidia and /sys/module/nvidia_uvm as links to its own
# module (kernel-open/nvidia/rmapi_node.c, uvm_node.c), so a link there is our module, not the
# stock driver; only a real directory means a stock module is resident.
stock_module_resident() { [ -e "/sys/module/$1" ] && [ ! -L "/sys/module/$1" ]; }
stock_nvidia_resident() { stock_module_resident nvidia; }
REFERENCE_BASE_VERSION=580.178.04
SUPPORTED_BASE_MAJOR="580 620"
detect_base_version() {
  local v d
  if [ -r "/sys/module/nvidia/version" ] && stock_nvidia_resident; then
    v=$(<"/sys/module/nvidia/version")
    if [ -n "$v" ]; then printf '%s\n' "$v"; return 0; fi
  fi
  for d in /usr/src/nvidia-srv-* /usr/src/nvidia-*; do
    [ -d "$d" ] || continue
    v=${d##/usr/src/nvidia-}
    v=${v#srv-}
    if [ -n "$v" ]; then printf '%s\n' "$v"; return 0; fi
  done
  printf '%s\n' "$REFERENCE_BASE_VERSION"
}
BASE_VERSION=${NV_BASE_VERSION:-$(detect_base_version)}
BASE_MAJOR=${BASE_VERSION%%.*}
case " $SUPPORTED_BASE_MAJOR " in
  *" $BASE_MAJOR "*) ;;
  *) echo "NOTE: base driver $BASE_VERSION is outside the supported set ($SUPPORTED_BASE_MAJOR); the 580-specific reference data will not match it." >&2 ;;
esac
echo "== base driver =="
echo "detected base: $BASE_VERSION (reference data in tools/ is for $REFERENCE_BASE_VERSION)"
# Which driver profile nvidia_rs.ko uses. A profile is per release and only takes effect when
# ga10x_gsp_rm names it: without it the module keeps the 580.178.04 path, whose interface and
# firmware packs do not match a 620 base. `auto` is not used because it resolves to the newest
# compiled-in profile, which may be a release this machine does not run. It needs ga10x_gsp=1,
# which is the module default.
PROFILE_FILE=src/nvidia/src/profile/v${BASE_VERSION//./_}.rs
case "$MODPROBE_ARGS" in
  *ga10x_gsp_rm*)
    echo "driver profile: the one in MODPROBE_ARGS is kept"
    ;;
  *)
    if [ -f "$PROFILE_FILE" ]; then
      MODPROBE_ARGS="$MODPROBE_ARGS ga10x_gsp_rm=$BASE_VERSION"
      echo "driver profile: $BASE_VERSION (ga10x_gsp_rm=$BASE_VERSION)"
    else
      echo "driver profile: none compiled in for $BASE_VERSION; keeping the 580.178.04 path"
    fi
    ;;
esac
INSTALL_VOLTA_FOREVER=${INSTALL_VOLTA_FOREVER:-auto}
SKIP_VOLTA_FOREVER=${SKIP_VOLTA_FOREVER:-0}
VOLTA_FOREVER_VERSION=${VOLTA_FOREVER_VERSION:-0.1.6}
VOLTA_FOREVER_DEFAULT_VERSION=0.1.6
VOLTA_FOREVER_DEFAULT_INSTALLER_SHA256=c71507aada55892087bce2df05621533ba9edf60cd805ac12bc0e6f55c5b52e1

sb_enabled() { mokutil --sb-state 2>/dev/null | grep -q 'SecureBoot enabled'; }
# mokutil exits non-zero when the key IS enrolled; under pipefail a plain pipeline would read as "not enrolled"
mok_enrolled() { local out; out=$(mokutil --test-key "$MOK_DER" 2>/dev/null || true); grep -q 'is already enrolled' <<<"$out"; }

has_volta_gpu() {
  local dev vendor id
  for dev in /sys/bus/pci/devices/*; do
    [ -r "$dev/vendor" ] && [ -r "$dev/device" ] || continue
    vendor=$(<"$dev/vendor")
    [ "$vendor" = "0x10de" ] || continue
    id=$(<"$dev/device")
    case "${id,,}" in
      0x1d81|0x1db1|0x1db2|0x1db3|0x1db4|0x1db5|0x1db6|0x1db7|0x1db8|0x1dba|0x1df0|0x1df2|0x1df5|0x1df6)
        return 0
        ;;
    esac
  done
  return 1
}

install_volta_forever() {
  if [ "$SKIP_VOLTA_FOREVER" = "1" ] || [ "$INSTALL_VOLTA_FOREVER" = "0" ]; then
    return 0
  fi
  if [ "$INSTALL_VOLTA_FOREVER" = "auto" ]; then
    if ! has_volta_gpu; then
      return 0
    fi
  elif [ "$INSTALL_VOLTA_FOREVER" != "1" ]; then
    echo "WARN: unknown INSTALL_VOLTA_FOREVER=$INSTALL_VOLTA_FOREVER (expected auto, 1, or 0); skipping volta-forever." >&2
    return 0
  fi

  local vf_prefix vf_bin vf_url vf_script expected_sha got_sha
  if [ "$(id -u)" = "0" ]; then
    vf_prefix=${VF_PREFIX:-/opt/volta-forever}
    vf_bin=${VF_BIN:-/usr/local/bin}
  else
    vf_prefix=${VF_PREFIX:-${XDG_DATA_HOME:-$HOME/.local/share}/volta-forever}
    vf_bin=${VF_BIN:-$HOME/.local/bin}
  fi

  if [ -x "$vf_bin/vf" ] && [ -f "$vf_prefix/volta-forever-$VOLTA_FOREVER_VERSION-linux-x86_64/VERSION" ]; then
    echo "== volta-forever =="
    echo "volta-forever v$VOLTA_FOREVER_VERSION already installed at $vf_bin/vf (set SKIP_VOLTA_FOREVER=1 to skip)."
    return 0
  fi

  echo "== volta-forever (CUDA 13 compatibility for Volta / V100) =="
  echo "Volta GPU detected; installing pinned volta-forever v$VOLTA_FOREVER_VERSION (set SKIP_VOLTA_FOREVER=1 to opt out)."
  vf_url="https://raw.githubusercontent.com/nbald/volta-forever/v${VOLTA_FOREVER_VERSION}/install.sh"
  vf_script=$(mktemp "${TMPDIR:-/tmp}/nvdriver-vf-install.XXXXXX")

  if command -v curl >/dev/null 2>&1; then
    if ! curl -fsSL --proto '=https' --proto-redir '=https' --retry 3 -o "$vf_script" "$vf_url"; then
      rm -f "$vf_script"
      echo "WARN: failed to download volta-forever installer ($vf_url); skipping (nvdriver itself is installed)." >&2
      return 0
    fi
  elif command -v wget >/dev/null 2>&1; then
    if ! wget -q --https-only -O "$vf_script" "$vf_url"; then
      rm -f "$vf_script"
      echo "WARN: failed to download volta-forever installer ($vf_url); skipping (nvdriver itself is installed)." >&2
      return 0
    fi
  else
    rm -f "$vf_script"
    echo "WARN: neither curl nor wget found; skipping volta-forever install." >&2
    return 0
  fi

  expected_sha=${VOLTA_FOREVER_INSTALLER_SHA256:-}
  if [ -z "$expected_sha" ] && [ "$VOLTA_FOREVER_VERSION" = "$VOLTA_FOREVER_DEFAULT_VERSION" ]; then
    expected_sha=$VOLTA_FOREVER_DEFAULT_INSTALLER_SHA256
  fi
  if [ -n "$expected_sha" ]; then
    got_sha=$(sha256sum "$vf_script" | awk '{print $1}')
    if [ "$got_sha" != "$expected_sha" ]; then
      rm -f "$vf_script"
      echo "WARN: volta-forever installer SHA-256 mismatch (got $got_sha, expected $expected_sha); refusing to run it." >&2
      return 0
    fi
  fi

  if ! VF_VERSION="$VOLTA_FOREVER_VERSION" sh "$vf_script"; then
    echo "WARN: volta-forever install did not complete; nvdriver itself is installed and verified." >&2
  fi
  rm -f "$vf_script"
}

echo "== build =="
make modules
KO_FILES=(kernel-open/nvidia_rs.ko)
HAS_MODESET_KO=0
HAS_DRM_KO=0
for opt_ko in kernel-open/nvidia_rs_modeset.ko kernel-open/nvidia_rs_drm.ko kernel-open/nvidia_rs_peermem.ko; do
  if [ -f "$opt_ko" ]; then
    KO_FILES+=("$opt_ko")
  fi
done
if [ -f kernel-open/nvidia_rs_modeset.ko ]; then HAS_MODESET_KO=1; fi
if [ -f kernel-open/nvidia_rs_drm.ko ]; then HAS_DRM_KO=1; fi
if [ "$BUILD_BRIDGES" = "1" ]; then
  make uvm-bridge
  make modeset-bridge
  KO_FILES+=(
    kernel-open/uvm_bridge/nvidia_rs_uvm_bridge.ko
    kernel-open/modeset_bridge/nvidia_rs_modeset_bridge.ko
  )
fi

if sb_enabled; then
  echo "== Secure Boot is enabled: signing =="
  if [ ! -r "$MOK_PRIV" ] && ! sudo test -r "$MOK_PRIV"; then
    echo "ABORT: Secure Boot is on and no MOK private key at $MOK_PRIV." >&2
    echo "       Unsigned modules will not load; the box would come up GPU-less." >&2
    echo "       Create one (e.g. 'sudo update-secureboot-policy --new-key') or set MOK_PRIV/MOK_DER." >&2
    exit 1
  fi
  if ! mok_enrolled; then
    echo "ABORT: $MOK_DER is not enrolled in the firmware; signed modules would still be rejected." >&2
    echo "       Run: sudo mokutil --import $MOK_DER ; reboot ; 'Enroll MOK' in MokManager. Then rerun." >&2
    exit 1
  fi
  for ko in "${KO_FILES[@]}"; do
    sudo "$SIGN_FILE" sha256 "$MOK_PRIV" "$MOK_DER" "$ko"
    modinfo -F signer "$ko" | grep -q . || { echo "ABORT: signing $ko failed" >&2; exit 1; }
  done
fi

echo "== unload =="
PERSISTENCED_WAS_ACTIVE=0
if systemctl is-active --quiet nvidia-persistenced 2>/dev/null; then
  PERSISTENCED_WAS_ACTIVE=1
fi
sudo systemctl stop nvidia-persistenced 2>/dev/null || true
for f in /dev/nvidia[0-9]* /dev/nvidiactl /dev/nvidia-uvm /dev/nvidia-modeset; do
  if mountpoint -q "$f" 2>/dev/null; then sudo umount "$f" 2>/dev/null || true; fi
done
if [ -d /sys/bus/pci/drivers/nvidia_rs ]; then
  for dev in /sys/bus/pci/drivers/nvidia_rs/[0-9a-f][0-9a-f][0-9a-f][0-9a-f]:*; do
    [ -e "$dev" ] || continue
    echo "$(basename "$dev")" | sudo tee /sys/bus/pci/drivers/nvidia_rs/unbind >/dev/null 2>&1 || true
  done
fi
if [ "$UNLOAD_STOCK" = "1" ]; then
  for m in nvidia_drm nvidia_modeset nvidia_uvm nvidia; do
    # Stock DRM/modeset modules can remain pinned by fbdev/DRM registration with no /dev/nvidia* holders (#178);
    # unload base nvidia last (#133, #177) and tolerate rmmod failure so install can proceed cleanly.
    module_list=$(lsmod)
    if grep -q "^$m " <<<"$module_list"; then
      if [ "$CONFIGURE_MODPROBE" = "1" ]; then
        sudo rmmod "$m" 2>/dev/null || echo "WARN: stock $m is still pinned; modprobe blacklist will keep it out after reboot." >&2
      else
        sudo rmmod "$m" 2>/dev/null || echo "WARN: stock $m is still pinned; CONFIGURE_MODPROBE=0, so configure a modprobe blacklist separately to keep it out after reboot." >&2
      fi
    fi
  done
else
  echo "Keeping stock NVIDIA modules loaded (UNLOAD_STOCK=0 / side-by-side mode)."
fi
STILL_PINNED=""
for m in nvidia_rs_drm nvidia_rs_modeset nvidia_rs_peermem nvidia_rs_modeset_bridge nvidia_rs_uvm_bridge nvidia_rs; do
  # A short-circuiting grep can give lsmod SIGPIPE under pipefail.
  module_list=$(lsmod)
  grep -q "^$m " <<<"$module_list" || continue
  sudo rmmod "$m" 2>/dev/null || STILL_PINNED="$STILL_PINNED $m"
done
if [ -n "$STILL_PINNED" ]; then
  echo "ABORT: these nvdriver modules are still loaded, so the running code would not be what was just built:$STILL_PINNED" >&2
  echo "       Stop GPU users and rerun: sudo fuser -v /dev/nvidia* /dev/dri/*" >&2
  echo "       A module pinned by a live reference cannot be removed: nvidia_rs_drm takes a module" >&2
  echo "       reference for each live GEM/fence object (nvidia_rs_drm.c:996, 1047, 1557, 1954) and" >&2
  echo "       releases it only when the last client closes, so an active KMS session must be closed." >&2
  exit 1
fi

echo "== install =="
# Pre-GSP packed firmware (GV100 / Maxwell / Pascal) is copied byte-for-byte from the kernel
# object the descriptor list was recovered from, so the object has to be the exact release the tool
# was built against (580.178.04). A 620 base is a GSP-RM release: GA10x and newer take a
# per-release GSP blob, not a pack, so a 620 object is named as such and skipped rather than fed
# to a tool whose tables are 580 addresses.
if [ "$EXTRACT_FIRMWARE" = "1" ] && [ -f tools/extract_gv100_firmware.py ]; then
  if [ ! -f "target/firmware/nvidia-rs/$REFERENCE_BASE_VERSION/gv100.fw" ]; then
    for cand in \
      "target/reference-$REFERENCE_BASE_VERSION/kernel/nvidia/nv-kernel.o_binary" \
      /usr/src/nvidia-srv-*/nvidia/nv-kernel.o_binary \
      /usr/src/nvidia-*/nvidia/nv-kernel.o_binary; do
      [ -r "$cand" ] || continue
      cand_ver=$(basename "$(dirname "$(dirname "$cand")")")
      cand_ver=${cand_ver#nvidia-}
      cand_ver=${cand_ver#srv-}
      if [ "$cand_ver" != "$REFERENCE_BASE_VERSION" ]; then
        echo "Skipping $cand: it is $cand_ver, and the descriptor list is $REFERENCE_BASE_VERSION data."
        continue
      fi
      echo "Extracting pre-GSP firmware packs (GV100 + Maxwell/Pascal) from $cand ..."
      python3 tools/extract_gv100_firmware.py --rm-object "$cand" --family all || \
        echo "WARN: firmware extraction from $cand did not match the $REFERENCE_BASE_VERSION digest; continuing." >&2
      break
    done
  fi
fi
# Install any extracted ROM/firmware packs (tools/extract_gv100_firmware.py writes
# under target/firmware) so first-open PMU/SEC2 bring-up finds them.
if [ -d target/firmware/nvidia-rs ]; then
  for fw in target/firmware/nvidia-rs/*/*.fw; do
    [ -e "$fw" ] || continue
    rel=${fw#target/firmware/}
    sudo install -d -m 0755 "/lib/firmware/$(dirname "$rel")"
    sudo install -m 0644 "$fw" "/lib/firmware/$rel"
  done
fi
# Copy GSP firmware blobs into /lib/firmware/nvidia/<ver>/ if found under /usr/src/nvidia*
# and not already installed.
for fwdir in /usr/src/nvidia*/firmware; do
  [ -d "$fwdir" ] || continue
  for gsp in "$fwdir"/gsp_*.bin; do
    [ -r "$gsp" ] || continue
    ver=$(basename "$(dirname "$fwdir")" | sed -E 's/^nvidia(-srv)?-//')
    if [ -n "$ver" ] && [ ! -f "/lib/firmware/nvidia/$ver/$(basename "$gsp")" ]; then
      sudo install -d -m 0755 "/lib/firmware/nvidia/$ver"
      sudo install -m 0644 "$gsp" "/lib/firmware/nvidia/$ver/$(basename "$gsp")"
    fi
  done
done
# Warn early when the GSP-RM blob for the base release we are built against is missing (#501).
# The driver asks for nvidia/<release>/gsp_ga10x.bin (gsp_tu10x.bin for Turing/GA100) for the
# profile it selects, so the blob has to belong to that release; another release's blob is
# rejected by the image version check, so copying it into this release's directory is not a fix.
gsp_present=0
gsp_dirs="/lib/firmware/nvidia/$BASE_VERSION /usr/lib/firmware/nvdriver/$BASE_VERSION"
if [ "$BASE_MAJOR" = "580" ]; then
  # The R580 runtime may try the other R580 release on ENOENT.
  gsp_dirs="$gsp_dirs /lib/firmware/nvidia/580.196.07 /usr/lib/firmware/nvdriver/580.196.07"
fi
for gsp_dir in $gsp_dirs; do
  for gsp_name in gsp_ga10x.bin gsp_tu10x.bin; do
    if [ -f "$gsp_dir/$gsp_name" ]; then
      gsp_present=1
    fi
  done
done
if [ "$gsp_present" = "0" ]; then
  other_gsp=$(ls /lib/firmware/nvidia/*/gsp_ga10x.bin /usr/lib/firmware/nvdriver/*/gsp_ga10x.bin 2>/dev/null | head -n 1 || true)
  if [ -n "$other_gsp" ]; then
    echo "WARN: no GSP-RM blob for base driver $BASE_VERSION (only found $other_gsp)." >&2
    echo "      Do NOT copy another release's blob into $BASE_VERSION/; the image version check rejects it." >&2
    echo "      Extract genuine $BASE_VERSION gsp_ga10x.bin (gsp_tu10x.bin for Turing/GA100) from" >&2
    echo "      NVIDIA-Linux-x86_64-$BASE_VERSION.run, or point NV_BASE_VERSION at the release the profile should use." >&2
  fi
fi
sudo install -d -m 0755 "$INSTALL_DIR"
for ko in "${KO_FILES[@]}"; do
  sudo install -m 0644 "$ko" "$INSTALL_DIR/"
done
sudo depmod -a "$KREL"

if [ "$CONFIGURE_MODPROBE" = "1" ]; then
  echo "== configure modprobe & autoload =="
  {
    cat <<'EOF'
# Managed by nvdriver ./install.sh (set CONFIGURE_MODPROBE=0 to opt out)
blacklist nouveau
blacklist nvidia
blacklist nvidia_drm
blacklist nvidia_modeset
blacklist nvidia_uvm
install nvidia /bin/false
install nvidia_drm /bin/false
install nvidia_modeset /bin/false
install nvidia_uvm /bin/false
alias char-major-195-* nvidia_rs
EOF
    printf 'options nvidia_rs %s\n' "$MODPROBE_ARGS"
    if [ "$LOAD_DESKTOP_KMS" = "1" ] && [ "$HAS_DRM_KO" = "1" ]; then
      echo "options nvidia_rs_drm modeset=1"
    fi
  } | sudo tee /etc/modprobe.d/nvdriver.conf >/dev/null
  {
    echo "nvidia_rs"
    if [ "$LOAD_DESKTOP_KMS" = "1" ]; then
      if [ "$HAS_MODESET_KO" = "1" ]; then
        echo "nvidia_rs_modeset"
      fi
      if [ "$HAS_DRM_KO" = "1" ]; then
        echo "nvidia_rs_drm"
      fi
    fi
    if [ "$BUILD_BRIDGES" = "1" ]; then
      echo "nvidia_rs_uvm_bridge"
      echo "nvidia_rs_modeset_bridge"
    fi
  } | sudo tee /etc/modules-load.d/nvdriver.conf >/dev/null
fi

if [ "$CONFIGURE_UDEV" = "1" ]; then
  echo "== configure udev permissions (real bind-mounted /dev/nvidia* nodes via systemd) =="
  sudo tee /etc/udev/rules.d/70-nvdriver.rules >/dev/null <<'EOF'
# Managed by nvdriver ./install.sh (set CONFIGURE_UDEV=0 to opt out)
# Note: /dev/nvidia* symlinks are intentionally omitted because nvidia-ctk cdi generate skips
# symlinks (#158); nvdriver-devnodes.service creates real bind mounts at boot.
# /dev/char/195:* symlinks are published so NVML char-major-195 lookups succeed (#178).
KERNEL=="nvidia-rs-rmapi-ctl", MODE="0666", SYMLINK+="char/195:255"
KERNEL=="nvidia-rs-uvm", MODE="0666", SYMLINK+="char/504:0"
KERNEL=="nvidia-rs-modeset", MODE="0666", SYMLINK+="char/195:254"
KERNEL=="nvidia-rs-rmapi-gpu[0-9]*", MODE="0666", SYMLINK+="char/195:%n"
# Standalone DRM KMS/render nodes exposed by nvidia_rs_drm
SUBSYSTEM=="drm", KERNEL=="card[0-9]*", DRIVERS=="nvidia_rs", MODE="0660"
SUBSYSTEM=="drm", KERNEL=="renderD[0-9]*", DRIVERS=="nvidia_rs", MODE="0666"
SUBSYSTEM=="drm", KERNEL=="card[0-9]*|renderD[0-9]*", DRIVERS=="nvidia_rs", TEST!="/etc/udev/rules.d/62-nvdriver-dev.rules", TEST!="/run/udev/rules.d/62-nvdriver-dev.rules", TAG+="uaccess"
EOF
  sudo udevadm control --reload-rules 2>/dev/null || true
  # A reload only affects future events: nodes that already exist were created before these
  # rules were loaded, so they are re-evaluated here.
  sudo udevadm trigger --subsystem-match=misc --subsystem-match=drm 2>/dev/null || true
fi

if [ "$BIND_DEV_NODES" = "1" ] && command -v systemctl >/dev/null 2>&1; then
  echo "== install boot-time /dev/nvidia* bind-mount service (Docker/CDI compatible) =="
  sudo install -m 0755 tools/bind_dev_nodes.sh /usr/local/sbin/nvdriver-bind-dev-nodes
  sudo tee /etc/systemd/system/nvdriver-devnodes.service >/dev/null <<'EOF'
[Unit]
Description=Bind-mount nvidia_rs character devices onto /dev/nvidia*
After=systemd-modules-load.service systemd-udev-trigger.service
Before=docker.service containerd.service nvidia-cdi-refresh.service nvidia-persistenced.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStartPre=/bin/sh -c 'for i in $(seq 1 60); do [ -c /dev/nvidia-rs-rmapi-ctl ] && exit 0; sleep 1; done; exit 1'
ExecStart=/usr/local/sbin/nvdriver-bind-dev-nodes --bind
ExecStop=/usr/local/sbin/nvdriver-bind-dev-nodes --unbind

[Install]
WantedBy=multi-user.target
EOF
  sudo systemctl daemon-reload 2>/dev/null || true
  sudo systemctl enable nvdriver-devnodes.service 2>/dev/null || true

  # If NVIDIA Container Toolkit's nvidia-cdi-refresh.service is present, ensure the
  # generated CDI spec includes a read-only /dev/char bind mount so NVML inside
  # containers can resolve misc-major nvidia_rs nodes (#159).
  if systemctl list-unit-files nvidia-cdi-refresh.service 2>/dev/null | grep -q nvidia-cdi-refresh; then
    if ! python3 -c 'import yaml' >/dev/null 2>&1; then
      echo "WARN: NVIDIA CDI integration requires PyYAML for python3. Install it and restart nvidia-cdi-refresh.service." >&2
    fi
    sudo install -m 0755 tools/patch_cdi.py /usr/local/sbin/nvdriver-cdi-patch
    sudo install -d -m 0755 /etc/systemd/system/nvidia-cdi-refresh.service.d
    sudo tee /etc/systemd/system/nvidia-cdi-refresh.service.d/10-nvdriver-dev-char.conf >/dev/null <<'EOF'
[Unit]
After=nvdriver-devnodes.service
[Service]
ExecStartPost=-/usr/local/sbin/nvdriver-cdi-patch /var/run/cdi/nvidia.yaml
EOF
    sudo systemctl daemon-reload 2>/dev/null || true
  fi
fi

echo "== reload =="
# The module options are word-split on purpose, but pci_target=* must not be glob-expanded
# against the repository directory.
set -f
# shellcheck disable=SC2086
sudo modprobe nvidia_rs $MODPROBE_ARGS
set +f
if [ "$LOAD_DESKTOP_KMS" = "1" ]; then
  if [ "$HAS_MODESET_KO" = "1" ]; then
    sudo modprobe nvidia_rs_modeset
  fi
  if [ "$HAS_DRM_KO" = "1" ]; then
    sudo modprobe nvidia_rs_drm modeset=1
  fi
fi
if [ "$BUILD_BRIDGES" = "1" ]; then
  if stock_nvidia_resident; then
    # The bridges re-export the symbol names stock nvidia owns (nvUvmInterface*, nvidia_get_rm_ops).
    # The module loader refuses a module that duplicates an already-exported symbol and reports it as
    # -ENOEXEC, which modprobe prints as "Exec format error", so a bridge cannot load while stock nvidia
    # is resident. It is skipped here with the reason instead of attempted and silently ignored.
    echo "Skipping bridge load: stock nvidia is resident and owns the symbols the bridges export." >&2
    echo "       dmesg names the symbol, e.g. 'exports duplicate symbol nvidia_get_rm_ops (owned by nvidia)'." >&2
    echo "       Unload stock nvidia, or use nvidia_rs.ko's built-in UVM with BUILD_BRIDGES=0." >&2
  else
    for bridge in nvidia_rs_uvm_bridge nvidia_rs_modeset_bridge; do
      sudo modprobe "$bridge" || echo "WARN: $bridge did not load; check dmesg for a duplicate-symbol refusal." >&2
    done
  fi
fi
if [ "$BIND_DEV_NODES" = "1" ]; then
  if stock_nvidia_resident; then
    # bind_dev_nodes.sh refuses to cover the stock driver's nodes; failing here under set -e would skip
    # the verify step after the host configuration above has already been written.
    echo "WARN: stock nvidia is still loaded; /dev/nvidia* not bound now; nvdriver-devnodes.service binds them on the next boot, once the blacklist keeps stock nvidia out." >&2
    echo "      On a host that keeps stock nvidia for another GPU, run ./uninstall.sh (or remove /etc/modprobe.d/nvdriver.conf and disable nvdriver-devnodes.service) before rerunning with BIND_DEV_NODES=0 CONFIGURE_MODPROBE=0." >&2
  else
    sudo bash tools/bind_dev_nodes.sh --bind
  fi
fi

echo "== verify =="
verified=0
compared=0
for ko in "${KO_FILES[@]}"; do
  m=$(basename "$ko" .ko)
  [ -e "/sys/module/$m" ] || continue
  built_src=$(modinfo -F srcversion "$ko" || true)
  loaded_src=$(cat "/sys/module/$m/srcversion" 2>/dev/null || true)
  echo "module file: $(modinfo -n "$ko")"
  echo "built srcversion: ${built_src:-none}, loaded: ${loaded_src:-none}"
  verified=$((verified + 1))
  if [ -z "$built_src" ]; then
    # A kernel built without CONFIG_MODULE_SRCVERSION_ALL has no srcversion, so the
    # loaded module cannot be identified from it. Nothing is claimed here: the module
    # loaded is the one modprobe inserted from the file just installed, which is the
    # strongest statement available on such a kernel.
    echo "  not compared: no srcversion in the module (kernel without CONFIG_MODULE_SRCVERSION_ALL)"
    continue
  fi
  [ "$built_src" = "$loaded_src" ] || {
    echo "ABORT: loaded $m srcversion differs from freshly built module" >&2
    exit 1
  }
  compared=$((compared + 1))
done
[ "$verified" -gt 0 ] || {
  echo "ABORT: none of the installed modules is loaded, so nothing was verified." >&2
  exit 1
}
echo "nvdriver installed and verified ($verified module(s), $compared compared by srcversion)."
if [ "$PERSISTENCED_WAS_ACTIVE" = "1" ]; then
  sudo systemctl start nvidia-persistenced 2>/dev/null || echo "WARN: nvidia-persistenced did not restart; check 'systemctl status nvidia-persistenced'." >&2
fi

install_volta_forever
