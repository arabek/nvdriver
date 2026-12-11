#!/usr/bin/env python3
"""Composition encoding cross-check (see drm-composition-encoding.md).

Checks the model's composition encoding against the authoritative definitions in the open
620.85.02 tree:

- method offsets and factor-select fields: clc37e.h (window) and clc37d.h (cursor);
- the switch that picks each factor: UpdateCompositionC3 (nvkms-evo3.c:4664-4829) and the
  cursor switch (nvkms-evo3.c:6189-6236);
- the model's constants and the values its unit test pins:
  src/nvidia/src/gpu/nvdisp_pushbuf.rs;
- the C mirror used by nvidia_rs_modeset.ko: kernel-open/nvidia-modeset/nvidia_rs_modeset.c.

Run from the repo root:
  python3 docs/tests/drm-composition-encoding.py
"""
import re
import sys

TREE = "tmp/open-gpu-kernel-modules-620.85.02"
RUST = "src/nvidia/src/gpu/nvdisp_pushbuf.rs"
CFILE = "kernel-open/nvidia-modeset/nvidia_rs_modeset.c"

def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()

fails = []

def check(what, got, want):
    if got != want:
        fails.append("%s: got %s, want %s" % (what, got, want))
        print("FAIL %s: got %s, want %s" % (what, got, want))
    else:
        print("ok   %s = %s" % (what, hex(got) if isinstance(got, int) else got))

hdr = read(TREE + "/src/common/sdk/nvidia/inc/class/clc37e.h")
cur = read(TREE + "/src/common/sdk/nvidia/inc/class/clc37d.h")
rust = read(RUST)
cfile = read(CFILE)

# --- method offsets -------------------------------------------------------
def define(text, name, base):
    # Banked defines look like NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION(a) (0x20A0 + (a)*0x400);
    # take the first hex number, which is the bank base part.
    m = re.search(r"#define\s+%s(?:\(a\))?\s+\(?0x([0-9a-fA-F]+)" % name, text)
    return base + int(m.group(1), 16) if base is not None else int(m.group(1), 16)

check("NVC37E_SET_COMPOSITION_CONTROL", define(hdr, "NVC37E_SET_COMPOSITION_CONTROL", None),
      int(re.search(r"WIN_SET_COMPOSITION_CONTROL: u32 = 0x([0-9a-f]+)", rust).group(1), 16))
check("C mirror comp control offset",
      int(re.search(r"#define\s+NVDISP_WIN_SET_COMP_CONTROL\s+0x([0-9a-f]+)U", cfile).group(1), 16),
      int(re.search(r"WIN_SET_COMPOSITION_CONTROL: u32 = 0x([0-9a-f]+)", rust).group(1), 16))
check("NVC37E_SET_COMPOSITION_CONSTANT_ALPHA", define(hdr, "NVC37E_SET_COMPOSITION_CONSTANT_ALPHA", None),
      int(re.search(r"WIN_SET_COMPOSITION_CONSTANT_ALPHA: u32 = 0x([0-9a-f]+)", rust).group(1), 16))
check("C mirror constant alpha offset",
      int(re.search(r"#define\s+NVDISP_WIN_SET_COMP_CONST_ALPHA\s+0x([0-9a-f]+)U", cfile).group(1), 16),
      int(re.search(r"WIN_SET_COMPOSITION_CONSTANT_ALPHA: u32 = 0x([0-9a-f]+)", rust).group(1), 16))
check("NVC37E_SET_COMPOSITION_FACTOR_SELECT", define(hdr, "NVC37E_SET_COMPOSITION_FACTOR_SELECT", None),
      int(re.search(r"WIN_SET_COMPOSITION_FACTOR_SELECT: u32 = 0x([0-9a-f]+)", rust).group(1), 16))
check("C mirror factor select offset",
      int(re.search(r"#define\s+NVDISP_WIN_SET_COMP_FACTOR_SEL\s+0x([0-9a-f]+)U", cfile).group(1), 16),
      int(re.search(r"WIN_SET_COMPOSITION_FACTOR_SELECT: u32 = 0x([0-9a-f]+)", rust).group(1), 16))

# head bank: clc37d.h uses 0x2000 + head * 0x400, so the model stores the in-bank offset.
check("NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION in-bank offset",
      define(cur, "NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION", None) - 0x2000,
      int(re.search(r"HEAD_SET_CONTROL_CURSOR_COMPOSITION: u32 = 0x([0-9a-f]+)", rust).group(1), 16))

# --- factor-select field shifts ------------------------------------------
fields = {
    "SRC_MATCH": "SRC_COLOR_FACTOR_MATCH_SELECT",
    "SRC_NOMATCH": "SRC_COLOR_FACTOR_NO_MATCH_SELECT",
    "DST_MATCH": "DST_COLOR_FACTOR_MATCH_SELECT",
    "DST_NOMATCH": "DST_COLOR_FACTOR_NO_MATCH_SELECT",
}
shift = {}
for short, full in fields.items():
    # A field definition is high:low, so the shift is the low bit.
    m = re.search(r"#define\s+NVC37E_SET_COMPOSITION_FACTOR_SELECT_%s\s+(\d+):(\d+)" % full, hdr)
    shift[short] = int(m.group(2))
    check("field %s shift" % short, shift[short],
          int(re.search(r"COMP_FACTOR_%s_SHIFT: u32 = (\d+)" % short, rust).group(1)))

# cursor fields (clc37d.h:854-864)
def low(text, name):
    return int(re.search(r"#define\s+%s\s+(\d+):(\d+)" % name, text).group(2))

cur_k1 = low(cur, "NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION_K1")
cur_cf = low(cur, "NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION_CURSOR_COLOR_FACTOR_SELECT")
cur_vf = low(cur, "NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION_VIEWPORT_COLOR_FACTOR_SELECT")
check("cursor K1 shift", cur_k1, 0)
check("cursor factor shift", cur_cf, 8)
check("viewport factor shift", cur_vf, 12)

def value(text, prefix, field, name):
    m = re.search(r"#define\s+%s_%s_%s\s+\(0x([0-9a-fA-F]+)\)" % (prefix, field, name), text)
    return int(m.group(1), 16)

# --- UpdateCompositionC3 switch, expressed with the header's own names ----
window_switch = {
    "OPAQUE": ("ONE", "ZERO"),
    "TRANSPARENT": ("ZERO", "ONE"),
    "PREMULT_ALPHA": ("K1", "NEG_K1_TIMES_SRC"),
    "NON_PREMULT_ALPHA": ("K1_TIMES_SRC", "NEG_K1_TIMES_SRC"),
    "PREMULT_SURFACE_ALPHA": ("K1", "NEG_K1_TIMES_SRC"),
    "NON_PREMULT_SURFACE_ALPHA": ("K1_TIMES_SRC", "NEG_K1_TIMES_SRC"),
}
index = {"OPAQUE": 0, "TRANSPARENT": 1, "PREMULT_ALPHA": 2, "NON_PREMULT_ALPHA": 3,
         "PREMULT_SURFACE_ALPHA": 4, "NON_PREMULT_SURFACE_ALPHA": 5}

def window_factor(nomatch, match):
    val = 0
    for mode, s, d in ((nomatch, "SRC_NOMATCH", "DST_NOMATCH"), (match, "SRC_MATCH", "DST_MATCH")):
        src, dst = window_switch[mode]
        val |= value(hdr, "NVC37E_SET_COMPOSITION_FACTOR_SELECT", fields[s], src) << shift[s]
        val |= value(hdr, "NVC37E_SET_COMPOSITION_FACTOR_SELECT", fields[d], dst) << shift[d]
    return val

# The model pins these in its unit test; parse them back out.
pinned = {}
# Read the pins from the test's expected table only, not from the constant-alpha asserts.
start = rust.index("let expected = [")
block = rust[start : rust.index("];", start)]
for m in re.finditer(r"\(BLEND_([A-Z_]+), (0x[0-9a-f]+)(?:u32)?\)", block):
    pinned[m.group(1)] = int(m.group(2), 16)
for mode in index:
    check("factor select for %s (KAPI: no-match half is OPAQUE)" % mode,
          window_factor("OPAQUE", mode), pinned[mode])

# C mirror values must equal the header values for the factors the model uses.
# Not every field defines every value name (SRC_COLOR_FACTOR_MATCH_SELECT has no
# NEG_K1_TIMES_SRC), so look the value up in whichever field defines it.
for name in ("ZERO", "ONE", "K1", "K1_TIMES_SRC", "NEG_K1_TIMES_SRC"):
    want = None
    for full in fields.values():
        m = re.search(r"#define\s+NVC37E_SET_COMPOSITION_FACTOR_SELECT_%s_%s\s+\(0x([0-9a-fA-F]+)\)"
                      % (full, name), hdr)
        if m:
            want = int(m.group(1), 16)
            break
    check("C mirror COMP_FACTOR_%s" % name,
          int(re.search(r"#define\s+COMP_FACTOR_%s\s+(\d+)U" % name, cfile).group(1)), want)

# --- cursor switch (nvkms-evo3.c:6189-6236) -------------------------------
cursor_switch = {
    "OPAQUE": (255, "K1", "ZERO"),
    "PREMULT_ALPHA": (255, "K1", "NEG_K1_TIMES_SRC"),
    "NON_PREMULT_ALPHA": (255, "K1_TIMES_SRC", "NEG_K1_TIMES_SRC"),
    "PREMULT_SURFACE_ALPHA": ("alpha", "K1", "NEG_K1_TIMES_SRC"),
    "NON_PREMULT_SURFACE_ALPHA": ("alpha", "K1_TIMES_SRC", "NEG_K1_TIMES_SRC"),
}
pinned_cursor = {}
for m in re.finditer(r"cursor_composition_value\(BLEND_([A-Z_]+), 0x80\), (0x[0-9a-f]+)\)", rust):
    pinned_cursor[m.group(1)] = int(m.group(2), 16)


for mode, (k1, cf, vf) in cursor_switch.items():
    k = 0x80 if k1 == "alpha" else k1
    val = k | (value(cur, "NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION",
                     "CURSOR_COLOR_FACTOR_SELECT", cf) << cur_cf)
    val |= value(cur, "NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION",
                 "VIEWPORT_COLOR_FACTOR_SELECT", vf) << cur_vf
    check("cursor composition value for %s (alpha 0x80)" % mode, val, pinned_cursor[mode])

# composition control: KAPI passes depth 0, so NVKMS uses MAX_LAYERS_PER_HEAD - layer.
max_layers = int(re.search(r"#define\s+NVKMS_MAX_LAYERS_PER_HEAD\s+(\d+)",
                           read(TREE + "/src/nvidia-modeset/interface/nvkms-api-types.h")).group(1))
depth_field = low(hdr, "NVC37E_SET_COMPOSITION_CONTROL_DEPTH")
check("composition control for the KAPI primary layer",
      (max_layers - 0) << depth_field, 0x80)
check("C mirror NVKMS_MAX_LAYERS_PER_HEAD",
      int(re.search(r"#define\s+NVKMS_MAX_LAYERS_PER_HEAD\s+(\d+)U", cfile).group(1)), max_layers)

print()
if fails:
    print("%d mismatch(es)" % len(fails))
    sys.exit(1)
print("all composition encoding values match the open-tree definitions")
