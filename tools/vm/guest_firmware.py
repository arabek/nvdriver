"""Shared OVMF (UEFI) pflash assembly for the QEMU guests.

Both guest runners boot through the direct `-kernel` loader by default; `--efi` switches to OVMF. The
variable store must be writable, so the harness uses its own copy: the installed OVMF files are read-only
for an unprivileged run, and writing to the shared store would change the host's firmware variables. The
code half is opened read-only because OVMF executes it in place. Each run gets its own store copy, so a
run cannot inherit EFI variables written by the previous one.
"""

import shutil
from pathlib import Path

EFI_DIR = Path(__file__).resolve().parents[2] / "tmp/efi"
EFI_CODE_CANDIDATES = (EFI_DIR / "OVMF_CODE.fd", Path("/usr/share/edk2/OvmfX64/OVMF_CODE.fd"))
EFI_VARS_CANDIDATES = (EFI_DIR / "OVMF_VARS.fd", Path("/usr/share/edk2/OvmfX64/OVMF_VARS.fd"))


def efi_pflash_args(root: Path, vars_name: str = "OVMF_VARS.fd") -> list[str]:
    """QEMU pflash drives for a UEFI guest, from a project-local copy of OVMF."""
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
