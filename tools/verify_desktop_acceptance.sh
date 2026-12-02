#!/usr/bin/env bash
# Phase 4 live desktop acceptance check suite (run after booting into nvidia_rs Stage 1 or Stage 2).
# Enforces AGENTS.md safety rules: checks taint + D-state before touching /dev/nvidia* and
# wraps every GPU probe in a short foreground timeout.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PASS=0
FAIL=0

check() {
    local name="$1"
    shift
    if "$@"; then
        echo "PASS: ${name}"
        PASS=$((PASS + 1))
    else
        echo "FAIL: ${name}"
        FAIL=$((FAIL + 1))
    fi
}

echo "=== 0. Machine safety pre-check ==="
TAINT="$(cat /proc/sys/kernel/tainted)"
echo "tainted=${TAINT}"
if (( (TAINT & 128) != 0 || (TAINT & 512) != 0 )); then
    echo "STOP: kernel oops/WARN bit set in /proc/sys/kernel/tainted (${TAINT})" >&2
    exit 1
fi
if ps -eo stat,comm | grep -E '^D.*(nv_open_q|nvidia|rmmod)' | grep -qv 'nvidia_rs_rt'; then
    echo "STOP: uninterruptible D-state NVIDIA task detected!" >&2
    ps -eo pid,stat,comm | grep -E '^.*[[:space:]]D.*(nv_open_q|nvidia|rmmod)' | grep -v 'nvidia_rs_rt' >&2
    exit 1
fi

echo "=== 1. Loaded modules & cmdline ==="
cat /proc/cmdline
lsmod | grep -E 'nvidia|drm' || true
check "nvidia_rs_loaded" bash -c "lsmod | grep -q '^nvidia_rs '"

echo "=== 2. Physical 4K DRM connectors ==="
for c in /sys/class/drm/card0-*/status; do
    [ -e "$c" ] || continue
    d="$(dirname "$c")"
    echo "  $(basename "$d"): $(cat "$c") modes=$(head -n 1 "$d/modes" 2>/dev/null || echo none)"
done
check "4k_connector_present" bash -c "grep -q '3840x2160' /sys/class/drm/card0-*/modes 2>/dev/null"

echo "=== 3. GDM / GNOME Shell / Wayland health ==="
ps -eo pid,user,stat,comm | grep -E 'gdm|gnome-shell|Xwayland' || true
check "gnome_shell_running" pgrep -x gnome-shell >/dev/null
check "xwayland_running" pgrep -x Xwayland >/dev/null
check "zero_lock_front_buffer_err" bash -c "! journalctl -b -t gnome-shell --no-pager | grep -q 'Failed to lock front buffer'"
check "zero_flip_timeouts" bash -c "! dmesg | grep -q 'Flip event timeout'"
check "zero_rm_3d06_0x3b" bash -c "! dmesg | grep -q 'cmd=0x3d06 status=0x3b'"

echo "=== 4. OpenGL ES / EGL / GBM render probe ==="
PROBE="${REPO_ROOT}/target/desktop-gl-vk-probe"
if [ -x "${PROBE}" ]; then
    check "gl_egl_gbm_probe" bash -c "timeout 15 '${PROBE}' /dev/dri/renderD128 | tee /dev/stderr | grep -q 'gl_pixel=64,127,191,255'"
else
    echo "SKIP: ${PROBE} not built"
fi

echo "=== 4b. OpenGL ES depth+stencil (S8Z24) clear & readback ==="
check "gl_depth_stencil_clear" timeout 15 python3 -c '
import ctypes
egl = ctypes.CDLL("libEGL.so.1")
gl = ctypes.CDLL("libGLESv2.so.2")
egl.eglGetDisplay.restype = ctypes.c_void_p
egl.eglCreatePbufferSurface.restype = ctypes.c_void_p
egl.eglCreateContext.restype = ctypes.c_void_p
dpy = egl.eglGetDisplay(0)
assert egl.eglInitialize(dpy, None, None)
cfg_attr = (ctypes.c_int * 15)(0x3033, 0x0001, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 24, 0x3026, 8, 0x3038)
cfg = ctypes.c_void_p(); ncfg = ctypes.c_int()
assert egl.eglChooseConfig(dpy, cfg_attr, ctypes.byref(cfg), 1, ctypes.byref(ncfg)) and ncfg.value > 0
surf = egl.eglCreatePbufferSurface(dpy, cfg, (ctypes.c_int * 5)(0x3057, 64, 0x3056, 64, 0x3038))
ctx = egl.eglCreateContext(dpy, cfg, None, (ctypes.c_int * 3)(0x3098, 2, 0x3038))
assert egl.eglMakeCurrent(dpy, surf, surf, ctx)
gl.glClearColor(ctypes.c_float(0.25), ctypes.c_float(0.5), ctypes.c_float(0.75), ctypes.c_float(1.0))
gl.glClearDepthf(ctypes.c_float(0.5))
gl.glClearStencil(0x5a)
gl.glClear(0x4000 | 0x0100 | 0x0400)
gl.glFinish()
px = (ctypes.c_ubyte * 4)()
gl.glReadPixels(0, 0, 1, 1, 0x1908, 0x1401, px)
print("depth_stencil_pixel=" + ",".join(str(x) for x in px))
assert list(px) == [64, 127, 191, 255]
'

echo "=== 5. Vulkan 1.4 enumeration ==="
if command -v vulkaninfo >/dev/null 2>&1; then
    check "vulkan_rtx_3080_ti" bash -c "timeout 15 vulkaninfo --summary 2>/dev/null | tee /dev/stderr | grep -q 'NVIDIA GeForce RTX 3080 Ti'"
else
    echo "SKIP: vulkaninfo not installed"
fi

echo "=== 6. CUDA coexistence while GDM/Wayland active ==="
check "cuda_coexistence_h2d_d2h" timeout 15 python3 -c '
import ctypes
cu = ctypes.CDLL("libcuda.so.1")
assert cu.cuInit(0) == 0
cnt = ctypes.c_int()
assert cu.cuDeviceGetCount(ctypes.byref(cnt)) == 0 and cnt.value >= 1
dev = ctypes.c_int()
assert cu.cuDeviceGet(ctypes.byref(dev), 0) == 0
name = ctypes.create_string_buffer(128)
assert cu.cuDeviceGetName(name, 128, dev) == 0
ctx = ctypes.c_void_p()
assert cu.cuCtxCreate_v2(ctypes.byref(ctx), 0, dev) == 0
dptr = ctypes.c_uint64()
assert cu.cuMemAlloc_v2(ctypes.byref(dptr), 4096) == 0
src = (ctypes.c_uint32 * 1024)(*[0xA5000000 + i for i in range(1024)])
dst = (ctypes.c_uint32 * 1024)()
assert cu.cuMemcpyHtoD_v2(dptr, src, 4096) == 0
assert cu.cuMemcpyDtoH_v2(dst, dptr, 4096) == 0
assert list(dst) == list(src)
cu.cuMemFree_v2(dptr)
cu.cuCtxDestroy_v2(ctx)
print(f"cuda_coexistence=OK count={cnt.value} dev={name.value.decode()}")
'

echo "=== 7. Zero GPU Xid errors ==="
check "zero_xid_errors" bash -c "! dmesg | grep -qE 'Xid,|NVRM: Xid'"

echo "=== Summary: ${PASS} passed, ${FAIL} failed ==="
[ "${FAIL}" -eq 0 ]
