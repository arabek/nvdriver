#!/usr/bin/env python3
"""Emit the RM control set a golden transcript actually served, as the committed tsv.

  controls_tsv.py GOLDEN.json [> captures/golden/controls.tsv]

Rows are `cmd  params_size  status  count`, tab-separated, sorted by command then size then
status, counted over every workload of the transcript. Only control steps are counted: allocs,
frees and plain ioctls are not controls. The header names the capture the rows came from, so a
tsv is always traceable to the golden file it was generated from.

The same grouping is what tests/offline/test_ioctl_capture.py checks the committed tsv against,
and what src/nvidia/tests/stock_capture_controls.rs compares with our tables; a tsv that is not
this output is a stale file, not evidence.
"""
import json
import sys
from collections import Counter


def controls(golden_path):
    data = json.loads(open(golden_path, encoding="utf-8").read())
    counts = Counter()
    for steps in data["workloads"].values():
        for step in steps:
            if step.get("kind") == "control":
                counts[(int(step["cmd"]), int(step["size"]), int(step["status"]))] += 1
    return counts


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if not argv:
        print("usage: controls_tsv.py GOLDEN.json", file=sys.stderr)
        return 2
    data = json.loads(open(argv[0], encoding="utf-8").read())
    counts = controls(argv[0])
    print(f"# cmd\tparams_size\tstatus\tcount  ({data['driver']}; status 0 = success)")
    for key in sorted(counts):
        cmd, size, status = key
        print(f"0x{cmd:x}\t{size}\t0x{status:x}\t{counts[key]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
