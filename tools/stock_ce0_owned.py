#!/usr/bin/env python3
"""Read matching stock CE0 packets from the CUDA probe's existing CPU VMAs."""
import json
import runpy
import struct
import sys
import threading
import time
from functools import partial
from pathlib import Path

from first_pbentry_owned import address, read_owned

CANDIDATES_PER_STAGE = 4
LATE_STAGE = "semaphore_c_end"
TIME_LIMIT = 8.0
CE_PACKET = (0x20018000, 0xc0b5, 0x20038090, None, None, 1, 0x200180c0, 0x14)
STAGES = {
    (0x20140000, 0x20018000): ("set_object", 8),
    (0x20140240, 0x20038090): ("semaphore_a", 16),
    (0x20140248, 0x20038090): (LATE_STAGE, 32),
}
MAX_CANDIDATES = CANDIDATES_PER_STAGE * len(STAGES)


def stage(state):
    if state["target"] != 6:
        return None
    # FIRST/FINAL are hardware bookkeeping. Retain the raw header in the
    # capture, but match the type, level, subchannel and method here.
    header = state["pb_header"] & 0xe0173ffc
    return STAGES.get((header, state["hdr_shadow"]))


def capture(state, read):
    result = {"registers": state}
    try:
        selected = stage(state)
        if selected is None or state["gp_get"] != state["gp_fetch"]:
            raise ValueError("no unambiguous fetched CE0 entry at a matching header")
        label, expected_get = selected
        result["stage"] = label
        log_entries = (state["gp_base_hi"] >> 16) & 0x1f
        if not 1 <= log_entries <= 16:
            raise ValueError("invalid or unsupported GPFIFO ring size")
        entries = 1 << log_entries
        if not all(0 <= state[key] < entries for key in ("gp_get", "gp_put")):
            raise ValueError("GP counters are outside the ring")
        slot = (state["gp_get"] - 1) & (entries - 1)
        gp = address(state["gp_base"] & ~7, state["gp_base_hi"]) + 8 * slot
        gp_bytes = read(gp, 8)
        gp0, gp1 = struct.unpack("<II", gp_bytes)
        pb = address(gp0 & ~3, gp1)
        size = ((gp1 >> 10) & 0x1fffff) * 4
        get_delta = address(state["get"] & ~3, state["get_hi"]) - pb
        fetch_delta = address(state["pb_fetch"] & ~3, state["pb_fetch_hi"]) - pb
        result.update(gp_slot=slot, gp_va=hex(gp), gp_words=[hex(gp0), hex(gp1)],
                      push_va=hex(pb), push_size=size, get_delta=get_delta,
                      fetch_delta=fetch_delta)
        if size != 32 or get_delta != expected_get or not get_delta <= fetch_delta <= size:
            raise ValueError("entry length or relative GET/PB_FETCH does not match the CE0 sample")
        # For the stock end-of-segment sample, GET and PB_FETCH are both
        # one-past-end. Read only the packet, never the address they name.
        if label == LATE_STAGE and state["pb_fetch_hi"] >> 11:
            raise ValueError("stock end sample still has outstanding fetch length")
        words = struct.unpack("<8I", read(pb, size))
        if read(gp, 8) != gp_bytes:
            raise ValueError("GPFIFO slot changed during snapshot")
        result["push_words"] = [hex(word) for word in words]
        result["packet_matches"] = all(want is None or have == want
                                       for have, want in zip(words, CE_PACKET))
        if label == LATE_STAGE:
            # The stock semaphore sequence value can differ between smoke runs.
            result["semaphore_payload"] = hex(words[5])
            result["packet_shape_matches"] = all(
                index == 5 or want is None or have == want
                for index, (have, want) in enumerate(zip(words, CE_PACKET))
            )
    except (OSError, ValueError, KeyError) as error:
        result["unavailable"] = str(error)
    return result


def watch(source, output, stop, read):
    deadline = time.monotonic() + TIME_LIMIT
    matched = set()
    seen = 0
    while not stop.is_set() and time.monotonic() < deadline and seen < MAX_CANDIDATES:
        offset = source.tell()
        line = source.readline(8193)
        if len(line) > 8192:
            break
        if not line.endswith("\n"):
            source.seek(offset)
            stop.wait(0.001)
            continue
        row = json.loads(line)
        result = capture(row["state"], read)
        result.update(unit=row["unit"], elapsed=row["elapsed"])
        output.write(json.dumps(result) + "\n")
        output.flush()
        seen += 1
        if result.get("packet_matches"):
            matched.add(result["stage"])
            if len(matched) == len(STAGES):
                break


def main():
    if len(sys.argv) != 6:
        raise SystemExit("usage: stock_ce0_owned.py MMIO_JSONL OWNED_JSONL READY GPU_NODE PROBE.py")
    source_path, output_path, ready, gpu_node, probe = sys.argv[1:]
    read = partial(read_owned, node_paths=("/dev/nvidiactl", gpu_node))
    with open(source_path, encoding="utf-8") as source, open(output_path, "x", encoding="utf-8") as output:
        stop = threading.Event()
        thread = threading.Thread(target=watch, args=(source, output, stop, read), daemon=True)
        thread.start()
        Path(ready).touch(exist_ok=False)
        try:
            sys.argv = [probe]
            sys.path.insert(0, str(Path(probe).resolve().parent))
            runpy.run_path(probe, run_name="__main__")
        finally:
            stop.set()
            thread.join()


if __name__ == "__main__":
    main()
