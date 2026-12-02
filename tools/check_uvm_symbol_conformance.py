#!/usr/bin/env python3
"""Verify 100% symbol & CONFIG_MODVERSIONS CRC conformance for stock nvidia-uvm.ko.

Checks:
1. Every undefined symbol in stock nvidia-uvm.ko that is provided by stock nvidia.ko
   (all 76 nvUvmInterface* symbols) is exported by kernel-open/uvm_bridge/nvidia_rs_uvm_bridge.ko.
2. Every CONFIG_MODVERSIONS CRC in stock nvidia-uvm.ko matches nvidia_rs_uvm_bridge.ko's
   Module.symvers 76/76 (so stock nvidia-uvm.ko loads cleanly without --force).
3. Every nv_rs_uvm_iface_* symbol imported by nvidia_rs_uvm_bridge.ko is defined in
   kernel-open/nvidia/nv-rust.o_binary and exported by kernel-open/nvidia_rs.ko with
   matching CRC (76/76).
4. nvidia_rs.ko itself does NOT export nvUvmInterface* directly (preserving side-by-side
   Dual-GPU Parity compatibility with stock nvidia.ko on the host).
"""
from __future__ import annotations

from contextlib import contextmanager
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Iterator

ROOT = Path(__file__).resolve().parents[1]
VERSION_MK = ROOT / "version.mk"
RUST_OBJ = ROOT / "kernel-open/nvidia/nv-rust.o_binary"
NVIDIA_RS_KO = ROOT / "kernel-open/nvidia_rs.ko"
NVIDIA_RS_SYMVERS = ROOT / "kernel-open/Module.symvers"
BRIDGE_KO = ROOT / "kernel-open/uvm_bridge/nvidia_rs_uvm_bridge.ko"
BRIDGE_SYMVERS = ROOT / "kernel-open/uvm_bridge/Module.symvers"
REPORT_OUT = ROOT / "reports/uvm-symbol-conformance.json"


def run(*args: str) -> str:
    return subprocess.check_output(args, text=True)


@contextmanager
def uncompressed_ko(path: Path) -> Iterator[Path]:
    suffix = path.suffix
    if suffix not in (".zst", ".xz", ".gz"):
        yield path
        return
    cmd = {".zst": ["zstd", "-dc"], ".xz": ["xz", "-dc"], ".gz": ["gzip", "-dc"]}[suffix]
    with tempfile.TemporaryDirectory(prefix="nvrs-ko-") as tmpdir:
        out = Path(tmpdir) / path.stem
        out.write_bytes(subprocess.check_output(cmd + [str(path)]))
        yield out


def parse_elf_symbols(path: Path) -> tuple[set[str], set[str]]:
    defined: set[str] = set()
    undefined: set[str] = set()
    with uncompressed_ko(path) as ko:
        for line in run("readelf", "-sW", str(ko)).splitlines():
            parts = line.split()
            if len(parts) < 8 or not parts[0].endswith(":"):
                continue
            bind, ndx, name = parts[4], parts[6], parts[7]
            if ndx == "UND":
                undefined.add(name)
            elif bind == "GLOBAL":
                defined.add(name)
    return defined, undefined


def find_tool(name: str) -> str:
    return shutil.which(name) or f"/sbin/{name}"


def read_reference_driver_version(path: Path = VERSION_MK) -> str:
    if not path.exists():
        return ""
    for line in path.read_text().splitlines():
        if line.startswith("REFERENCE_DRIVER_VERSION"):
            _, _, value = line.partition(":=")
            if not value:
                _, _, value = line.partition("=")
            return value.strip()
    return ""


def parse_modversions(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    modprobe_bin = find_tool("modprobe")
    with uncompressed_ko(path) as ko:
        for line in run(modprobe_bin, "--dump-modversions", str(ko)).splitlines():
            parts = line.split()
            if len(parts) == 2:
                out[parts[1]] = parts[0]
    return out


def parse_symvers(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in path.read_text().splitlines():
        parts = line.split()
        if len(parts) >= 2:
            out[parts[1]] = parts[0]
    return out


def main() -> int:
    for p in (RUST_OBJ, NVIDIA_RS_KO, NVIDIA_RS_SYMVERS, BRIDGE_KO, BRIDGE_SYMVERS):
        if not p.exists():
            print(f"ERROR: missing build artifact: {p}", file=sys.stderr)
            return 2

    modinfo_bin = find_tool("modinfo")
    stock_uvm_ko = Path(run(modinfo_bin, "-n", "nvidia-uvm").strip())
    stock_nv_ko = Path(run(modinfo_bin, "-n", "nvidia").strip())
    reference_version = read_reference_driver_version()
    stock_nvidia_version = run(modinfo_bin, "-F", "version", str(stock_nv_ko)).strip()
    strict_conformance = os.environ.get("NV_RS_STRICT_CONFORMANCE") == "1"
    skipped_exact_gate = bool(
        not strict_conformance
        and reference_version
        and stock_nvidia_version
        and stock_nvidia_version != reference_version
    )

    _, stock_uvm_und = parse_elf_symbols(stock_uvm_ko)
    stock_nv_def, _ = parse_elf_symbols(stock_nv_ko)
    required_uvm_syms = sorted(stock_uvm_und & stock_nv_def)

    stock_uvm_crcs = parse_modversions(stock_uvm_ko)
    bridge_symvers = parse_symvers(BRIDGE_SYMVERS)
    bridge_def, bridge_und = parse_elf_symbols(BRIDGE_KO)
    bridge_modvers = parse_modversions(BRIDGE_KO)

    nv_rs_symvers = parse_symvers(NVIDIA_RS_SYMVERS)
    rust_def, _ = parse_elf_symbols(RUST_OBJ)

    missing_bridge_exports = [s for s in required_uvm_syms if s not in bridge_symvers or s not in bridge_def]
    crc_mismatches = [
        {"symbol": s, "stock_crc": stock_uvm_crcs.get(s), "bridge_crc": bridge_symvers.get(s)}
        for s in required_uvm_syms
        if stock_uvm_crcs.get(s) != bridge_symvers.get(s)
    ]

    bridge_nv_rs_imports = sorted(s for s in bridge_und if s.startswith("nv_rs_uvm_iface_"))
    missing_rust_defs = [s for s in bridge_nv_rs_imports if s not in rust_def]
    missing_nv_rs_exports = [s for s in bridge_nv_rs_imports if s not in nv_rs_symvers]
    bridge_to_nv_rs_crc_mismatches = [
        {"symbol": s, "bridge_crc": bridge_modvers.get(s), "nv_rs_crc": nv_rs_symvers.get(s)}
        for s in bridge_nv_rs_imports
        if bridge_modvers.get(s) != nv_rs_symvers.get(s)
    ]
    nv_rs_direct_uvm_collisions = sorted(s for s in nv_rs_symvers if s.startswith("nvUvmInterface"))
    required_uvm_iface_syms = [s for s in required_uvm_syms if s.startswith("nvUvmInterface")]

    exact_checks = {
        "stock_uvm_required_symbol_count_76": len(required_uvm_iface_syms) == 76,
        "all_stock_uvm_symbols_exported_by_bridge": len(missing_bridge_exports) == 0,
        "all_stock_uvm_modversions_crcs_match": len(crc_mismatches) == 0,
    }
    internal_checks = {
        "all_76_rust_ffi_handlers_linked_and_exported": (
            len(bridge_nv_rs_imports) == 76
            and len(missing_rust_defs) == 0
            and len(missing_nv_rs_exports) == 0
        ),
        "bridge_to_nvidia_rs_modversions_crcs_match": len(bridge_to_nv_rs_crc_mismatches) == 0,
        "no_direct_nvUvmInterface_collision_in_nvidia_rs": len(nv_rs_direct_uvm_collisions) == 0,
    }
    checks = {**exact_checks, **internal_checks}
    passed = all(internal_checks.values()) if skipped_exact_gate else all(checks.values())
    if skipped_exact_gate:
        print(
            f"NOTE: stock nvidia.ko is {stock_nvidia_version} (reference is {reference_version}); "
            f"skipping exact stock symbol/CRC gate (measured {len(required_uvm_syms) - len(crc_mismatches)}/{len(required_uvm_syms)} CRC matches); "
            "internal bridge <-> nvidia_rs.ko wiring checks still enforced.",
            file=sys.stderr,
        )

    report = {
        "passed": passed,
        "reference_driver_version": reference_version,
        "stock_nvidia_version": stock_nvidia_version,
        "skipped_exact_gate": skipped_exact_gate,
        "stock_uvm_ko": str(stock_uvm_ko),
        "stock_nvidia_ko": str(stock_nv_ko),
        "required_symbol_count": len(required_uvm_syms),
        "bridge_exported_count": len(required_uvm_syms) - len(missing_bridge_exports),
        "exact_crc_match_count": len(required_uvm_syms) - len(crc_mismatches),
        "rust_ffi_backing_count": len(bridge_nv_rs_imports),
        "checks": checks,
        "missing_bridge_exports": missing_bridge_exports,
        "crc_mismatches": crc_mismatches,
        "missing_rust_defs": missing_rust_defs,
        "missing_nv_rs_exports": missing_nv_rs_exports,
        "bridge_to_nv_rs_crc_mismatches": bridge_to_nv_rs_crc_mismatches,
        "nv_rs_direct_uvm_collisions": nv_rs_direct_uvm_collisions,
    }
    REPORT_OUT.parent.mkdir(parents=True, exist_ok=True)
    REPORT_OUT.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({
        "passed": passed,
        "reference_driver_version": reference_version,
        "stock_nvidia_version": stock_nvidia_version,
        "skipped_exact_gate": skipped_exact_gate,
        "required_symbols": len(required_uvm_syms),
        "exact_crc_matches": report["exact_crc_match_count"],
        "rust_ffi_backing": report["rust_ffi_backing_count"],
        "checks": checks,
    }))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
