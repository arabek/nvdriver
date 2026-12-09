#!/usr/bin/env python3
"""A/B parity: the same workloads against stock `nvidia.ko` and against `nvidia_rs.ko`, each in its
own disposable QEMU/KVM guest with the GPU passed through, then both transcripts diffed against the
recorded golden.

Why guests: the host kernel crashed twice on 2026-12-09 on the path where the module owning the card
is swapped. Inside a guest a driver oops costs a VM exit instead of a machine, so both drivers can be
run against the same card in one session without either being loaded on the host. The host never owns
the card: it only holds it on vfio-pci.

  python3 tools/vm/run_vfio_pair.py --self-check     # offline; no GPU, no sysfs, no QEMU
  python3 tools/vm/run_vfio_pair.py --dry-run        # build the initramfs, print both QEMU commands
  python3 tools/vm/run_vfio_pair.py                  # stock guest, then nvidia_rs guest, then diff
  python3 tools/vm/run_vfio_pair.py --workload cuda-basic --arms ours

The stock arm is the control: its transcript is what the golden was recorded from, so a divergence
there means the guest environment differs, not that the model is wrong. The model arm is compared with
the same golden through the same baseline as tools/ioctl_capture/replay_live.sh, so a guest run and a
host run are judged by the same rules.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

# One source of truth for the default passthrough card.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_vfio_guest import resolve_default_bdfs

ROOT = Path(__file__).resolve().parents[2]
GUEST_RUNNER = ROOT / "tools/vm/run_vfio_guest.py"
REPLAY_DIFF = ROOT / "tools/ioctl_capture/replay_diff.py"
SHIM_SRC = ROOT / "tools/ioctl_capture/nv_ioctl_capture.c"
SHIM_OUT = ROOT / "captures/.build/nv_ioctl_capture.so"
DEFAULT_GOLDEN = ROOT / "captures/golden/stock-620.85.02.json"
DEFAULT_BDF = "0000:0e:00.0"
ARMS = ("stock", "ours")

# Workloads as they run inside the guest: the repo is mounted read-write at /repo, so captures
# written under /repo/captures land in the host's captures tree through the 9p share.
WORKLOADS = [
    ("nvidia-smi-L", "nvidia-smi -L"),
    ("nvidia-smi", "nvidia-smi"),
    ("cuda-basic", "python3 /repo/tools/ioctl_capture/cuda_basic.py"),
    ("probe-smi-q", "nvidia-smi -q"),
]

STEP_RE = re.compile(r"NV_RS_VFIO_STEP (\S+) rc=(\d+) records=(\d+)")


def build_shim() -> Path:
    """Build the ioctl capture shim the guest loads with LD_PRELOAD (same command as capture_stock.sh)."""
    SHIM_OUT.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        ["gcc", "-shared", "-fPIC", "-O1", "-pthread", "-o", str(SHIM_OUT), str(SHIM_SRC), "-ldl"],
        check=True,
    )
    return SHIM_OUT


def select_workloads(names):
    """Workload subset, in WORKLOADS order, so the guest runs them in the same order as the golden."""
    if not names:
        return list(WORKLOADS)
    wanted = set(names)
    picked = [w for w in WORKLOADS if w[0] in wanted]
    missing = wanted - {w[0] for w in picked}
    if missing:
        raise RuntimeError(f"unknown workload(s): {sorted(missing)} (known: {[w[0] for w in WORKLOADS]})")
    return picked


def build_guest_capture_cmd(arm, workloads, timeout_s) -> str:
    """The guest command: each workload under the capture shim, one JSONL per workload.

    Each step prints `NV_RS_VFIO_STEP <name> rc=<rc> records=<n>` so a failing workload is attributed
    to that workload instead of to the whole run, and so an empty capture is visible as records=0.
    `timeout` is the BusyBox applet, and the shim writes through the 9p share, so a guest that dies
    mid-workload leaves the records it already flushed."""
    cap = f"/repo/captures/guest/{arm}"
    lines = [f"mkdir -p {cap}", "export LD_PRELOAD=/repo/captures/.build/nv_ioctl_capture.so"]
    for name, cmd in workloads:
        # The shim opens its output with fopen(..., "a"), so a capture left by an earlier run would be
        # appended to and the record count would no longer describe this run.
        lines.append(f"rm -f {cap}/{name}.jsonl")
        lines.append(f"NV_CAPTURE_OUT={cap}/{name}.jsonl timeout -k 5 {timeout_s} {cmd}")
        lines.append(f'echo "NV_RS_VFIO_STEP {name} rc=$?" records=$(wc -l < {cap}/{name}.jsonl)')
    return "\n".join(lines)


def build_guest_args(arm, bdf, cmd, guest_timeout, dry_run, unload, modparams: str = "",
                    efi: bool = False) -> list[str]:
    """Arguments for one guest run. `arm` is the driver name the guest runner takes."""
    driver = "stock" if arm == "stock" else "rust"
    args = [sys.executable, str(GUEST_RUNNER), "--bdf", bdf, "--driver", driver,
            "--timeout", str(guest_timeout), "--cmd", cmd]
    if dry_run:
        args.append("--dry-run")
    if not unload:
        args.append("--no-unload")
    if modparams:
        args += ["--modparams", modparams]
    if efi:
        args.append("--efi")
    return args


def parse_steps(text: str):
    """(name, rc, records) for each guest step line, in the order the guest printed them."""
    return [(m.group(1), int(m.group(2)), int(m.group(3))) for m in STEP_RE.finditer(text)]


def baseline_path(golden: Path, workload: str) -> Path:
    """The per-golden baseline, named after the golden's stem, as replay_live.sh uses it."""
    return ROOT / "captures/baseline" / golden.stem / f"{workload}.json"


def plan_pair(bdf, arms, workloads, golden, timeout_s, guest_timeout, unload, dry_run=False,
          modparams: str = "", efi: bool = False):
    """The full A/B plan: one guest run per arm, then one diff per arm per workload."""
    bad = [a for a in arms if a not in ARMS]
    if bad:
        raise RuntimeError(f"unknown arm(s): {bad} (known: {list(ARMS)})")
    if not golden.exists():
        raise RuntimeError(f"missing golden capture: {golden}")
    chosen = select_workloads(workloads)
    plan = []
    for arm in arms:
        plan.append({
            "arm": arm,
            "guest_args": build_guest_args(arm, bdf, build_guest_capture_cmd(arm, chosen, timeout_s),
                                           guest_timeout, dry_run, unload, modparams, efi),
            "captures": {w[0]: ROOT / "captures/guest" / arm / f"{w[0]}.jsonl" for w in chosen},
            "baseline": {w[0]: baseline_path(golden, w[0]) for w in chosen},
        })
    return plan


def _check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def run_self_check() -> int:
    # 1. Guest command assembly: capture dir per arm, shim through the repo share, per-step lines.
    cmd = build_guest_capture_cmd("ours", [("cuda-basic", "python3 /repo/tools/ioctl_capture/cuda_basic.py")], 60)
    _check("mkdir -p /repo/captures/guest/ours" in cmd, "capture dir per arm")
    _check("LD_PRELOAD=/repo/captures/.build/nv_ioctl_capture.so" in cmd, "shim path in the guest")
    _check("NV_CAPTURE_OUT=/repo/captures/guest/ours/cuda-basic.jsonl timeout -k 5 60 python3" in cmd,
           "capture output and bounded run")
    _check('echo "NV_RS_VFIO_STEP cuda-basic rc=$?" records=$(wc -l < /repo/captures/guest/ours/cuda-basic.jsonl)' in cmd,
           "per-step line")
    _check("rm -f /repo/captures/guest/ours/cuda-basic.jsonl" in cmd, "stale capture removed before the run")

    # 2. Workload selection keeps golden order and refuses unknown names.
    _check([w[0] for w in select_workloads(["probe-smi-q", "nvidia-smi-L"])] == ["nvidia-smi-L", "probe-smi-q"],
           "workload order follows the golden")
    try:
        select_workloads(["nope"])
        raise AssertionError("expected unknown workload to raise")
    except RuntimeError:
        pass

    # 3. Step lines parse in print order, including a workload that timed out (rc=124).
    steps = parse_steps('NV_RS_VFIO_STEP nvidia-smi-L rc=0 records=41\n'
                        'NV_RS_VFIO_STEP cuda-basic rc=124 records=0\n')
    _check(steps == [("nvidia-smi-L", 0, 41), ("cuda-basic", 124, 0)], "step lines parsed")

    # 4. Arm name maps to the driver the guest runner takes, and the baseline is per golden.
    args = build_guest_args("stock", DEFAULT_BDF, "true", 300, False, True)
    _check(args[args.index("--driver") + 1] == "stock", "stock arm")
    args = build_guest_args("ours", DEFAULT_BDF, "true", 300, True, False)
    _check(args[args.index("--driver") + 1] == "rust", "ours arm maps to the guest runner's rust driver")
    _check("--dry-run" in args and "--no-unload" in args, "dry-run and no-unload pass through")
    args = build_guest_args("ours", DEFAULT_BDF, "true", 300, True, False, "ga10x_gsp_rm=620")
    _check(args[args.index("--modparams") + 1] == "ga10x_gsp_rm=620",
           "modparams pass through to the guest insmod")
    _check("--modparams" not in build_guest_args("stock", DEFAULT_BDF, "true", 300, True, False),
           "no modparams passed when none are given")
    _check("--efi" not in build_guest_args("stock", DEFAULT_BDF, "true", 300, True, False),
           "the direct loader is used when --efi is not given")
    _check("--efi" in build_guest_args("stock", DEFAULT_BDF, "true", 300, True, False, "", True),
           "--efi passes through to the guest runner")
    _check(baseline_path(Path("captures/golden/stock-620.85.02.json"), "cuda-basic")
           == ROOT / "captures/baseline/stock-620.85.02/cuda-basic.json", "baseline per golden stem")

    # 5. The plan refuses a missing golden and an unknown arm instead of running a guest.
    try:
        plan_pair(DEFAULT_BDF, ["stock"], ["nvidia-smi"], ROOT / "captures/golden/missing.json", 60, 300, True)
        raise AssertionError("expected missing golden to raise")
    except RuntimeError as exc:
        _check("missing golden" in str(exc), "missing golden error")
    try:
        plan_pair(DEFAULT_BDF, ["bogus"], ["nvidia-smi"], DEFAULT_GOLDEN, 60, 300, True)
        raise AssertionError("expected unknown arm to raise")
    except RuntimeError as exc:
        _check("unknown arm" in str(exc), "unknown arm error")

    print(json.dumps({"self_check": "PASS", "checks": 5}, indent=2))
    return 0


def run_arm(entry, dry_run):
    """Run one arm through the guest runner and return its JSON report."""
    proc = subprocess.run(entry["guest_args"], capture_output=True, text=True)
    try:
        report = json.loads(proc.stdout)
    except json.JSONDecodeError:
        return {"arm": entry["arm"], "error": f"guest runner returned no JSON: {proc.stdout.strip()[:400]}",
                "exit": proc.returncode}
    if dry_run:
        return report
    log = Path(report.get("log", ""))
    report["steps"] = parse_steps(log.read_text()) if log.exists() else []
    return report


def diff_arm(entry, arm_report, dry_run):
    """Diff each workload capture against the golden, with the per-golden baseline."""
    diffs = {}
    for name, capture in entry["captures"].items():
        step = next((s for s in arm_report.get("steps", []) if s[0] == name), None)
        if dry_run:
            diffs[name] = {"skipped": "dry-run"}
            continue
        if step is None:
            diffs[name] = {"error": "no step line for this workload"}
            continue
        if not capture.exists():
            diffs[name] = {"error": f"capture not written: {capture}"}
            continue
        proc = subprocess.run([sys.executable, str(REPLAY_DIFF), "diff", str(DEFAULT_GOLDEN), name,
                               str(capture), "--baseline", str(entry["baseline"][name])],
                              capture_output=True, text=True)
        diffs[name] = {"rc": proc.returncode, "output": proc.stdout.strip(),
                       "records": step[2], "step_rc": step[1]}
    return diffs


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Run the same workloads against stock and nvidia_rs in two "
                                             "disposable QEMU/KVM guests and diff both against the golden")
    ap.add_argument("--self-check", action="store_true", help="Offline unit tests; touches no GPU, sysfs or QEMU")
    ap.add_argument("--bdf", default=None, help=f"PCI BDF to pass through (default {DEFAULT_BDF})")
    ap.add_argument("--arms", default=",".join(ARMS), help="comma list of arms: stock,ours")
    ap.add_argument("--workload", action="append", default=[], help="limit to this workload (repeatable)")
    ap.add_argument("--golden", default=str(DEFAULT_GOLDEN), help="golden transcript to diff against")
    ap.add_argument("--timeout", type=int, default=60, help="per-workload timeout inside the guest")
    ap.add_argument("--guest-timeout", type=int, default=300, help="QEMU wall-clock timeout per arm")
    ap.add_argument("--modparams", default="", help="extra module parameters for the guest insmod; the "
                        "ours arm needs ga10x_gsp_rm=620 where only the 620.85.02 firmware is installed")
    ap.add_argument("--no-unload", action="store_true", help="do not let the guest runner unload host modules")
    ap.add_argument("--dry-run", action="store_true", help="print both plans; build no shim, touch no sysfs")
    ap.add_argument("--efi", action="store_true", help="boot each arm's guest through OVMF (UEFI) rather than "
                        "QEMU's direct kernel loader; passed through to the guest runner")
    args = ap.parse_args(argv)
    if args.self_check:
        return run_self_check()

    bdf = args.bdf or resolve_default_bdfs()[0]
    arms = [a.strip() for a in args.arms.split(",") if a.strip()]
    plan = plan_pair(bdf, arms, args.workload, Path(args.golden), args.timeout, args.guest_timeout,
                     not args.no_unload, args.dry_run, args.modparams, args.efi)

    if not args.dry_run:
        build_shim()

    report = {"bdf": bdf, "golden": str(args.golden), "dry_run": args.dry_run,
            "boot_mode": "efi" if args.efi else "loader", "arms": {}}
    rc_total = 0
    for entry in plan:
        arm_report = run_arm(entry, args.dry_run)
        diffs = diff_arm(entry, arm_report, args.dry_run)
        new = 0
        for d in diffs.values():
            if "skipped" in d or "error" in d or d.get("rc") != 0:
                new += 1
        passed = arm_report.get("passed") is True and new == 0
        report["arms"][entry["arm"]] = {"guest": arm_report, "diffs": diffs,
                                        "new_divergences": new, "passed": passed}
        if not passed and not args.dry_run:
            rc_total = 1

    out = ROOT / "reports/vfio-pair.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return rc_total


if __name__ == "__main__":
    raise SystemExit(main())