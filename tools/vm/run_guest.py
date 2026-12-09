#!/usr/bin/env python3
from pathlib import Path
import argparse
import hashlib
import json
import os
import pwd
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from guest_results import validate_guest_results


def _decode_stream(chunk):
    if chunk is None:
        return ""
    if isinstance(chunk, bytes):
        return chunk.decode(errors="replace")
    return str(chunk)


def _parse_ram_mb(raw):
    try:
        value = int(raw)
    except (TypeError, ValueError):
        raise SystemExit(f"invalid NV_RS_VM_RAM_MB={raw!r}: positive integer expected")
    if value <= 0:
        raise SystemExit(f"invalid NV_RS_VM_RAM_MB={raw!r}: positive integer expected")
    return str(value)


EFI_DIR = Path(__file__).resolve().parents[2] / "tmp/efi"
EFI_CODE_CANDIDATES = (EFI_DIR / "OVMF_CODE.fd", Path("/usr/share/edk2/OvmfX64/OVMF_CODE.fd"))
EFI_VARS_CANDIDATES = (EFI_DIR / "OVMF_VARS.fd", Path("/usr/share/edk2/OvmfX64/OVMF_VARS.fd"))


def efi_pflash_args(root: Path, vars_name: str = "OVMF_VARS.fd") -> list[str]:
    """QEMU pflash drives for a UEFI guest, from a project-local copy of OVMF.

    The variable store must be writable, so the harness uses its own copy: the installed OVMF files are
    read-only for an unprivileged run, and writing to the shared store would change the host's firmware
    variables. The code half is opened read-only because OVMF executes it in place.
    """
    code = next((p for p in EFI_CODE_CANDIDATES if p.is_file()), None)
    vars_src = next((p for p in EFI_VARS_CANDIDATES if p.is_file()), None)
    if code is None or vars_src is None:
        raise SystemExit(
            "no OVMF for --efi; looked for a code file in "
            + ", ".join(str(p) for p in EFI_CODE_CANDIDATES)
            + " and a variable store in "
            + ", ".join(str(p) for p in EFI_VARS_CANDIDATES)
        )
    dest = root / "tmp/efi" / vars_name
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest != vars_src:
        shutil.copyfile(vars_src, dest)
    return [
        "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
        "-drive", f"if=pflash,format=raw,file={dest}",
    ]


def main(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument("--iommu", action="store_true")
    parser.add_argument("--efi", action="store_true",
                        help="boot through OVMF (UEFI) instead of QEMU's direct kernel loader; the guest "
                             "gets its memory map from the UEFI memory map, so a run can differ from the "
                             "loader path")
    options = parser.parse_args(argv)
    R = Path(__file__).resolve().parents[2]
    O = R / "target/vm"
    user = pwd.getpwuid(os.getuid()).pw_name
    ram_mb = _parse_ram_mb(os.environ.get("NV_RS_VM_RAM_MB", "1024"))
    qemu = (
        ["qemu-system-x86_64"]
        if os.access("/dev/kvm", os.R_OK | os.W_OK)
        else ["sudo", "-n", "-u", user, "-g", "kvm", "qemu-system-x86_64"]
    )
    args = qemu + [
        "-machine", "q35,accel=kvm",
        "-cpu", "host",
        "-m", ram_mb,
        "-smp", "2",
        "-nodefaults",
        "-display", "none",
        "-serial", "stdio",
        "-monitor", "none",
        "-no-reboot",
        "-nic", "none",
        "-device", "edu,addr=01.0,dma_mask=4294967295",
        "-kernel", str(O / "vmlinuz"),
        "-initrd", str(O / "initramfs.cpio.gz"),
        "-append", "console=ttyS0 rdinit=/init panic=-1 nokaslr ignore_loglevel",
    ]
    if options.iommu:
        args[args.index("-append") + 1] += " intel_iommu=on iommu.strict=1"
        args += ["-device", "intel-iommu,intremap=off,caching-mode=on"]
    suffix = ("-iommu" if options.iommu else "") + ("-efi" if options.efi else "")
    firmware = []
    if options.efi:
        # Each run gets its own variable store copy, so a run cannot inherit EFI variables written by the
        # previous one.
        pflash = efi_pflash_args(R, f"OVMF_VARS{suffix}.fd")
        args += pflash
        firmware = [Path(a.split("file=", 1)[1]) for a in pflash[1::2]]
    timeout = False
    validation_errors = []
    required_inputs = (O / "vmlinuz", O / "initramfs.cpio.gz", R / "target/vm-module/nv_rs_edu_test.ko") + tuple(firmware)
    missing = [str(p.relative_to(R)) for p in required_inputs if not p.is_file()]
    if missing:
        out = ""
        code = None
        for rel in missing:
            validation_errors.append(f"missing EDU guest artifact: {rel}")
    else:
        try:
            p = subprocess.run(args, capture_output=True, text=True, timeout=90)
            out = p.stdout + p.stderr
            code = p.returncode
        except subprocess.TimeoutExpired as e:
            timeout = True
            out = _decode_stream(e.stdout) + _decode_stream(e.stderr)
            code = None
        except OSError as e:
            out = ""
            code = None
            validation_errors.append(f"cannot launch EDU guest: {e}")

    reports = R / "reports"
    reports.mkdir(exist_ok=True)
    (reports / f"vm-adapter{suffix}-serial.log").write_text(out)
    results = []
    for match in re.findall(r"NV_RS_VM_PASS ([^\r\n]*)", out):
        try:
            result = json.loads(match)
        except json.JSONDecodeError:
            validation_errors.append("unreadable EDU guest result")
            continue
        if not isinstance(result, dict):
            validation_errors.append("EDU guest result is not a JSON object")
            continue
        results.append(result)
    validation_errors.extend(validate_guest_results(results, out, options.iommu))

    input_hashes = {}
    for artifact in required_inputs:
        relative = str(artifact.relative_to(R))
        try:
            input_hashes[relative] = hashlib.sha256(artifact.read_bytes()).hexdigest()
        except OSError as e:
            validation_errors.append(f"cannot hash EDU guest input {relative}: {e}")

    d = {
        "passed": not timeout and code == 0 and not validation_errors,
        "validation_errors": validation_errors,
        "exit_code": code,
        "timeout": timeout,
        "guest_results": results,
        "command": args,
        "scope": "Real Linux PCI/MMIO/coherent-DMA/IRQ adapters and Rust-backed unpublished GV100-format page tables and coherent instance blocks in QEMU EDU, not NVIDIA hardware or CUDA parity. Production adapter sources use guest-only EDU admission macro.",
        "boot_mode": "efi" if options.efi else "loader",
        "inputs": input_hashes,
        "specification": "https://www.qemu.org/docs/master/specs/edu.html",
    }
    (reports / f"vm-adapter{suffix}-validation.json").write_text(json.dumps(d, indent=2) + "\n")
    print(json.dumps(d, indent=2))
    return 0 if d["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
