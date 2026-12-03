#!/usr/bin/env python3
"""Closed-world 580.178.04 parity ledger generator.

Audits the stock 580.178.04 driver binaries in `target/stock-580-kmods/` and
userspace callers (`libcuda.so.1`, `libnvidia-ml.so.1`) against `src/` and
`kernel-open/`, writing:
  - reports/parity_ledger_580.json
  - docs/PARITY_LEDGER.md
"""

from __future__ import annotations

import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
STOCK_DIR = ROOT / "target" / "stock-580-kmods"
OPEN_GPU_CTRL = pathlib.Path(
    "/home/geodd/open-gpu-kernel-modules/src/common/sdk/nvidia/inc/ctrl"
)

# (code, name, escape_rs_ident_or_none, exclusion_reason_or_none)
NV_ESCAPES = [
    (0x27, "NV_ESC_RM_ALLOC_MEMORY", "RM_ALLOC_MEMORY", None),
    (0x28, "NV_ESC_RM_ALLOC_OBJECT", "RM_ALLOC_OBJECT", None),
    (0x29, "NV_ESC_RM_FREE", "RM_FREE", None),
    (0x2A, "NV_ESC_RM_CONTROL", "RM_CONTROL", None),
    (0x2B, "NV_ESC_RM_ALLOC", "RM_ALLOC", None),
    (0x34, "NV_ESC_RM_DUP_OBJECT", "RM_DUP_OBJECT", None),
    (0x35, "NV_ESC_RM_SHARE", "RM_SHARE", None),
    (0x39, "NV_ESC_RM_I2C_ACCESS", "RM_I2C_ACCESS", None),
    (0x41, "NV_ESC_RM_IDLE_CHANNELS", "RM_IDLE_CHANNELS", None),
    (0x4A, "NV_ESC_RM_VID_HEAP_CONTROL", "RM_VID_HEAP_CONTROL", None),
    (0x4D, "NV_ESC_RM_ACCESS_REGISTRY", "RM_ACCESS_REGISTRY", None),
    (0x4E, "NV_ESC_RM_MAP_MEMORY", "RM_MAP_MEMORY", None),
    (0x4F, "NV_ESC_RM_UNMAP_MEMORY", "RM_UNMAP_MEMORY", None),
    (0x52, "NV_ESC_RM_GET_EVENT_DATA", "RM_GET_EVENT_DATA", None),
    (0x54, "NV_ESC_RM_ALLOC_CONTEXT_DMA2", "RM_ALLOC_CONTEXT_DMA2", None),
    (0x56, "NV_ESC_RM_ADD_VBLANK_CALLBACK", None, "Legacy pre-NVKMS vblank callback (unused on NVKMS/headless Linux)"),
    (0x57, "NV_ESC_RM_MAP_MEMORY_DMA", None, None),
    (0x58, "NV_ESC_RM_UNMAP_MEMORY_DMA", None, None),
    (0x59, "NV_ESC_RM_BIND_CONTEXT_DMA", "RM_BIND_CONTEXT_DMA", None),
    (0x5C, "NV_ESC_RM_EXPORT_OBJECT_TO_FD", None, "Superseded in 580 by NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD (0x00003d05, ported in node.rs)"),
    (0x5D, "NV_ESC_RM_IMPORT_OBJECT_FROM_FD", None, "Superseded in 580 by NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD (0x00003d06, ported in node.rs)"),
    (0x5E, "NV_ESC_RM_UPDATE_DEVICE_MAPPING_INFO", "RM_UPDATE_DEVICE_MAPPING_INFO", None),
    (0x5F, "NV_ESC_RM_LOCKLESS_DIAGNOSTIC", "LOCKLESS_DIAGNOSTIC", None),
    (0xC8, "NV_ESC_CARD_INFO", "CARD_INFO", None),
    (0xC9, "NV_ESC_REGISTER_FD", "REGISTER_FD", None),
    (0xCE, "NV_ESC_ALLOC_OS_EVENT", "ALLOC_OS_EVENT", None),
    (0xCF, "NV_ESC_FREE_OS_EVENT", "FREE_OS_EVENT", None),
    (0xD1, "NV_ESC_STATUS_CODE", "STATUS_CODE", None),
    (0xD2, "NV_ESC_CHECK_VERSION_STR", "CHECK_VERSION_STR", None),
    (0xD3, "NV_ESC_IOCTL_XFER_CMD", "IOCTL_XFER_CMD", None),
    (0xD4, "NV_ESC_ATTACH_GPUS_TO_FD", "ATTACH_GPUS_TO_FD", None),
    (0xD5, "NV_ESC_QUERY_DEVICE_INTR", None, None),
    (0xD6, "NV_ESC_SYS_PARAMS", "SYS_PARAMS", None),
    (0xD7, "NV_ESC_NUMA_INFO", "NUMA_INFO", None),
    (0xD8, "NV_ESC_SET_NUMA_STATUS", None, None),
    (0xD9, "NV_ESC_EXPORT_TO_DMABUF_FD", None, None),
    (0xDA, "NV_ESC_WAIT_OPEN_COMPLETE", "WAIT_OPEN_COMPLETE", None),
    (0xDB, "NV_ESC_INIT_GPUS", None, "VMware-only ioctl (absent from Linux stock 580.178.04 nvidia.ko)"),
]


def collect_our_rm_hex_constants() -> set[int]:
    vals: set[int] = set()
    for path in (ROOT / "src" / "nvidia" / "src" / "rmapi").glob("*.rs"):
        if path.name.endswith("_tests.rs") or path.name == "control_table.rs":
            continue
        text = path.read_text()
        for m in re.finditer(r"\b0x([0-9a-fA-F][0-9a-fA-F_]{0,15})\b", text):
            raw = m.group(1).replace("_", "")
            if len(raw) <= 8:
                vals.add(int(raw, 16))
    return vals


def audit_escapes() -> list[dict]:
    node_rs = (ROOT / "src" / "nvidia" / "src" / "rmapi" / "node.rs").read_text()
    rmapi_c = (ROOT / "kernel-open" / "nvidia" / "rmapi_node.c").read_text()
    entries = []
    for code, name, rs_ident, excl in NV_ESCAPES:
        hx = f"0x{code:02x}"
        if excl:
            entries.append(
                {
                    "id": f"{hx}:{name}",
                    "domain": "rmapi_escapes",
                    "status": "INTENTIONALLY_EXCLUDED",
                    "note": excl,
                }
            )
            continue
        in_c = bool(
            re.search(rf"\bNV_RS_ESC_[A-Z0-9_]+\s+{hx}\b", rmapi_c, re.I)
            or re.search(rf"==\s*{hx}\b", rmapi_c, re.I)
            or (code == 0xD3 and "struct nv_rs_xfer xfer;" in rmapi_c)
        )
        in_rs = bool(re.search(rf"\b{hx}\b", node_rs, re.I)) or (
            rs_ident is not None
            and (f"escape::{rs_ident}" in node_rs or f"ESC_{rs_ident}" in node_rs)
        )
        if in_rs or in_c:
            status = "PORTED"
            where = " + ".join(w for w, b in [("rmapi/node.rs", in_rs), ("rmapi_node.c", in_c)] if b)
            note = f"Dispatched in {where}"
        else:
            status = "MISSING"
            note = "Not dispatched in rmapi/node.rs or kernel-open/nvidia/rmapi_node.c"
        entries.append(
            {
                "id": f"{hx}:{name}",
                "domain": "rmapi_escapes",
                "status": status,
                "note": note,
            }
        )
    return entries


def audit_control_table() -> list[dict]:
    ct = (ROOT / "src" / "nvidia" / "src" / "rmapi" / "control_table.rs").read_text()
    impl_cmds = collect_our_rm_hex_constants()
    entries = []
    for m in re.finditer(
        r"m\((0x[0-9a-f]+),\s*(0x[0-9a-f]+),\s*(0x[0-9a-f]+),\s*(\d+),\s*(\d+),\s*(\d+)\)",
        ct,
    ):
        cmd = int(m.group(2), 16)
        psize = int(m.group(5))
        hid = int(m.group(6))
        status = "PORTED" if cmd in impl_cmds else "MISSING"
        entries.append(
            {
                "id": f"0x{cmd:08x}",
                "domain": "rm_control_table_580",
                "status": status,
                "note": f"handler=_nv{hid:06d}rm param_size={psize}",
            }
        )
    return entries


def audit_rm_controls_userspace() -> list[dict]:
    our_cmds = collect_our_rm_hex_constants()
    server_rs = (ROOT / "src" / "nvidia" / "src" / "rmapi" / "server.rs").read_text()
    has_null_handler = "is_null_command(request.cmd)" in server_rs

    stock_cmds: dict[int, str] = {}
    if OPEN_GPU_CTRL.exists():
        for h in OPEN_GPU_CTRL.rglob("*.h"):
            txt = h.read_text(errors="ignore")
            for m in re.finditer(
                r"#define\s+(NV(?:0000|0080|2080|90F1|A06C|A06F|C36F)_CTRL_CMD_[A-Z0-9_]+)\s+\(0x([0-9a-fA-F]+)U?\)",
                txt,
            ):
                val = int(m.group(2), 16)
                name = m.group(1)
                if "PFM_REQ_HNDLR" in name or "_GPS_SYS_" in name or "_GPS_DATA_" in name:
                    continue
                if val < 0x100 and not name.endswith("_NULL"):
                    continue
                stock_cmds[val] = name

    nv_kernel = (STOCK_DIR / "nvidia" / "nv-kernel.o_binary").read_bytes()
    userspace_libs = [
        ("cuda", pathlib.Path("/usr/lib/x86_64-linux-gnu/libcuda.so.1")),
        ("nvml", pathlib.Path("/usr/lib/x86_64-linux-gnu/libnvidia-ml.so.1")),
    ]
    lib_bytes = [(tag, p.read_bytes()) for tag, p in userspace_libs if p.exists()]

    # Controls verified absent from stock 580 kernel RM exported tables (userspace-RMAPI-lib-only
    # or unexported/removed; stock kernel RM returns NV_ERR_NOT_SUPPORTED, matching our server.rs).
    non_kernel_rm_controls = {
        0x00000149: "Absent from stock 580 kernel RM exported tables (returns NOT_SUPPORTED)",
        0x0000027A: "Absent from stock 580 kernel RM exported tables (returns NOT_SUPPORTED)",
        0x00000291: "Absent from stock 580 kernel RM exported tables (returns NOT_SUPPORTED)",
        0x00000481: "Debug-only lock meter (absent from release 580 kernel RM)",
        0x00000485: "Debug-only lock meter (absent from release 580 kernel RM)",
        0x00000B06: "Absent from stock 580 kernel RM exported tables (returns NOT_SUPPORTED)",
        0x00003D04: "Userspace RMAPI-lib-only control (never sent to kernel RM)",
        0x00003D07: "Absent from stock 580 kernel RM exported tables (returns NOT_SUPPORTED)",
        0x00003D09: "Userspace RMAPI-lib-only control (refreshes userspace RMAPI device list)",
        0x20801321: "Absent from stock 580 kernel RM exported tables (returns NOT_SUPPORTED)",
    }

    entries = []
    for val, name in sorted(stock_cmds.items()):
        pat = val.to_bytes(4, "little")
        in_rm = pat in nv_kernel
        callers = [tag for tag, data in lib_bytes if pat in data]
        if not (in_rm and callers):
            continue
        if val in non_kernel_rm_controls:
            entries.append(
                {
                    "id": f"0x{val:08x}:{name}",
                    "domain": "rm_controls_userspace",
                    "status": "INTENTIONALLY_EXCLUDED",
                    "callers": callers,
                    "note": non_kernel_rm_controls[val],
                }
            )
            continue
        if (val & 0xFFFF) == 0 and has_null_handler:
            status = "PORTED"
            note = f"Handled generically by is_null_command() in rmapi/server.rs (callers: {','.join(callers)})"
        elif val in our_cmds:
            status = "PORTED"
            note = f"Implemented in src/nvidia/src/rmapi/ (callers: {','.join(callers)})"
        else:
            status = "MISSING"
            note = f"In stock 580.178.04 nv-kernel.o_binary + {','.join(callers)}; missing from src/nvidia/src/rmapi/"
        entries.append(
            {
                "id": f"0x{val:08x}:{name}",
                "domain": "rm_controls_userspace",
                "status": status,
                "callers": callers,
                "note": note,
            }
        )
    return entries


def audit_uvm() -> list[dict]:
    nm_uvm = subprocess.check_output(
        ["nm", str(STOCK_DIR / "nvidia-uvm.ko")], text=True
    )
    api_syms = sorted(set(re.findall(r"\buvm_api_\w+", nm_uvm)))
    uvm_rs = "\n".join(
        p.read_text()
        for p in (ROOT / "src" / "nvidia" / "src" / "uvm").glob("*.rs")
        if not p.name.endswith("_tests.rs")
    )
    aliases = {
        "uvm_api_register_gpu_va_space": "UVM_REGISTER_GPU_VASPACE",
        "uvm_api_unregister_gpu_va_space": "UVM_UNREGISTER_GPU_VASPACE",
    }
    internal_helpers = {"uvm_api_range_type_check"}
    entries = []
    for sym in api_syms:
        if sym in internal_helpers:
            entries.append(
                {
                    "id": sym,
                    "domain": "uvm_ioctls",
                    "status": "INTENTIONALLY_EXCLUDED",
                    "note": "Internal helper in stock nvidia-uvm.ko (not a userspace ioctl)",
                }
            )
            continue
        const_name = aliases.get(sym, "UVM_" + sym[len("uvm_api_") :].upper())
        if const_name in uvm_rs:
            status = "PORTED"
            note = f"Handled in src/nvidia/src/uvm/ ({const_name})"
        else:
            status = "MISSING"
            note = f"Expected {const_name} not found in src/nvidia/src/uvm/"
        entries.append(
            {
                "id": sym,
                "domain": "uvm_ioctls",
                "status": status,
                "note": note,
            }
        )
    return entries


def audit_drm() -> list[dict]:
    nm_drm = subprocess.check_output(
        ["nm", str(STOCK_DIR / "nvidia-drm.ko")], text=True
    )
    drm_ioctls = sorted(
        s
        for s in set(re.findall(r"\bnv_drm_\w*_ioctl\b", nm_drm))
        if s != "nv_drm_ioctl"
    )
    our_drm = (ROOT / "kernel-open" / "nvidia-drm" / "nvidia_rs_drm.c").read_text()
    drm_aliases = {
        "nv_drm_grant_permission_ioctl": "NVIDIA_GRANT_PERMISSIONS",
        "nv_drm_revoke_permission_ioctl": "NVIDIA_REVOKE_PERMISSIONS",
    }
    entries = []
    for sym in drm_ioctls:
        stem = sym[len("nv_drm_") : -len("_ioctl")].upper()
        macro = drm_aliases.get(sym, f"NVIDIA_{stem}")
        if macro in our_drm:
            # Distinguish full/headless handlers from -EOPNOTSUPP UAPI placeholders
            if re.search(rf"DRM_IOCTL_DEF_DRV\({macro},\s*nv_rs_drm_eopnotsupp\b", our_drm):
                status = "PARTIAL"
                note = f"UAPI struct + ioctl {macro} wired in nvidia_rs_drm.c (returns -EOPNOTSUPP until GEM/fence backend)"
            else:
                status = "PORTED"
                note = f"Wired in kernel-open/nvidia-drm/nvidia_rs_drm.c as {macro}"
        else:
            status = "MISSING"
            note = f"In stock nvidia-drm.ko ({sym}); not wired in nvidia_rs_drm.c"
        entries.append(
            {
                "id": sym,
                "domain": "drm_ioctls",
                "status": status,
                "note": note,
            }
        )
    return entries


def write_markdown(report: dict) -> None:
    lines = [
        "# Stock 580.178.04 Closed-World Parity Ledger",
        "",
        "Generated by `python3 tools/build_parity_ledger.py` against `target/stock-580-kmods/` and host `libcuda.so.1` / `libnvidia-ml.so.1`.",
        "",
        "| Domain | PORTED | PARTIAL | MISSING | INTENTIONALLY_EXCLUDED |",
        "|---|---:|---:|---:|---:|",
    ]
    for dom, c in report["summary"].items():
        lines.append(
            f"| `{dom}` | {c['PORTED']} | {c['PARTIAL']} | {c['MISSING']} | {c['INTENTIONALLY_EXCLUDED']} |"
        )
    t = report["totals"]
    lines.append(
        f"| **TOTAL** | **{t['PORTED']}** | **{t['PARTIAL']}** | **{t['MISSING']}** | **{t['INTENTIONALLY_EXCLUDED']}** |"
    )
    lines.append("")
    lines.append("## Remaining `MISSING` / `PARTIAL` Entries")
    lines.append("")
    for e in report["entries"]:
        if e["status"] in ("MISSING", "PARTIAL"):
            lines.append(f"- **[{e['status']}]** `{e['domain']}` `{e['id']}` — {e['note']}")
    (ROOT / "docs" / "PARITY_LEDGER.md").write_text("\n".join(lines) + "\n")


def main() -> int:
    all_entries = (
        audit_escapes()
        + audit_control_table()
        + audit_rm_controls_userspace()
        + audit_uvm()
        + audit_drm()
    )
    by_domain: dict[str, dict[str, int]] = {}
    for e in all_entries:
        d = by_domain.setdefault(
            e["domain"],
            {"PORTED": 0, "PARTIAL": 0, "MISSING": 0, "INTENTIONALLY_EXCLUDED": 0},
        )
        d[e["status"]] += 1

    report = {
        "reference_driver": "580.178.04",
        "summary": by_domain,
        "totals": {
            k: sum(v[k] for v in by_domain.values())
            for k in ("PORTED", "PARTIAL", "MISSING", "INTENTIONALLY_EXCLUDED")
        },
        "entries": all_entries,
    }
    (ROOT / "reports" / "parity_ledger_580.json").write_text(
        json.dumps(report, indent=2) + "\n"
    )
    write_markdown(report)

    print("=== Closed-World 580.178.04 Parity Ledger Summary ===")
    for dom, counts in by_domain.items():
        print(
            f"  {dom:24s} | PORTED:{counts['PORTED']:4d} | PARTIAL:{counts['PARTIAL']:2d} | MISSING:{counts['MISSING']:3d} | EXCL:{counts['INTENTIONALLY_EXCLUDED']:2d}"
        )
    print(f"  {'TOTAL':24s} | {report['totals']}")
    print("\n=== Remaining MISSING / PARTIAL Entries ===")
    for e in all_entries:
        if e["status"] in ("MISSING", "PARTIAL"):
            print(f"  [{e['status']:7s}] {e['domain']:22s} | {e['id']} — {e['note']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
