# Composition encoding cross-check ("drm-composition-encoding.py")

**Source:** [drm-composition-encoding.py](drm-composition-encoding.py) - recomputes the composition
method values from the authoritative definitions in the open 620.85.02 tree and compares them with
the model's constants, the values the model's unit test pins, and the C mirror used by
nvidia_rs_modeset.ko.

The Rust unit test it cross-checks is
src/nvidia/src/gpu/nvdisp_pushbuf.rs::tests::composition_encoding_matches_update_composition_c3
(part of cargo test --workspace, which tools/validate_all.sh runs).

## What it verifies

1. Method offsets: NVC37E_SET_COMPOSITION_CONTROL 0x2ec, ..._CONSTANT_ALPHA 0x2f0,
   ..._FACTOR_SELECT 0x2f4 (clc37e.h), and the head-bank cursor composition offset
   0x20a0 + head * 0x400, i.e. 0xa0 inside the bank (clc37d.h:853).
2. Factor-select field shifts from the header's own high:low definitions: src match 3:0,
   src no-match 7:4, dst match 11:8, dst no-match 15:12; cursor K1 7:0, cursor factor 11:8,
   viewport factor 15:12.
3. The value each blend mode produces, computed from the switch in UpdateCompositionC3
   (nvkms-evo3.c:4711-4790) and the cursor switch (nvkms-evo3.c:6189-6236), for the KAPI shape
   where blendingMode[0] is left OPAQUE and only blendingMode[1] is copied (nvkms-kapi.c:2870-2872).
4. That the C mirror's defines equal the header values.

## Run

```sh
python3 docs/tests/drm-composition-encoding.py
cargo test --workspace composition_encoding_matches_update_composition_c3
```

## Measured 2026-12-11 (oldbox)

python3 docs/tests/drm-composition-encoding.py:

```text
ok   NVC37E_SET_COMPOSITION_CONTROL = 0x2ec
ok   C mirror comp control offset = 0x2ec
ok   NVC37E_SET_COMPOSITION_CONSTANT_ALPHA = 0x2f0
ok   C mirror comp constant alpha offset = 0x2f0
ok   C mirror comp factor select offset = 0x2f4
ok   NVC37D_HEAD_SET_CONTROL_CURSOR_COMPOSITION in-bank offset = 0xa0
ok   field SRC_MATCH shift = 0x0
ok   field SRC_NOMATCH shift = 0x4
ok   field DST_MATCH shift = 0x8
ok   field DST_NOMATCH shift = 0xc
ok   cursor K1 shift = 0x0
ok   cursor factor shift = 0x8
ok   viewport factor shift = 0xc
ok   factor select for OPAQUE (KAPI: no-match half is OPAQUE) = 0x11
ok   factor select for TRANSPARENT (KAPI: no-match half is OPAQUE) = 0x110
ok   factor select for PREMULT_ALPHA (KAPI: no-match half is OPAQUE) = 0x712
ok   factor select for NON_PREMULT_ALPHA (KAPI: no-match half is OPAQUE) = 0x715
ok   factor select for PREMULT_SURFACE_ALPHA (KAPI: no-match half is OPAQUE) = 0x712
ok   factor select for NON_PREMULT_SURFACE_ALPHA (KAPI: no-match half is OPAQUE) = 0x715
ok   C mirror COMP_FACTOR_ZERO = 0x0
ok   C mirror COMP_FACTOR_ONE = 0x1
ok   C mirror COMP_FACTOR_K1 = 0x2
ok   C mirror COMP_FACTOR_K1_TIMES_SRC = 0x5
ok   C mirror COMP_FACTOR_NEG_K1_TIMES_SRC = 0x7
ok   cursor composition value for OPAQUE (alpha 0x80) = 0x2ff
ok   cursor composition value for PREMULT_ALPHA (alpha 0x80) = 0x72ff
ok   cursor composition value for NON_PREMULT_ALPHA (alpha 0x80) = 0x75ff
ok   cursor composition value for PREMULT_SURFACE_ALPHA (alpha 0x80) = 0x7280
ok   cursor composition value for NON_PREMULT_SURFACE_ALPHA (alpha 0x80) = 0x7580
ok   composition control for the KAPI primary layer = 0x80
ok   C mirror NVKMS_MAX_LAYERS_PER_HEAD = 0x8

all composition encoding values match the open-tree definitions
```

cargo test --workspace composition_encoding_matches_update_composition_c3:

```text
test gpu::display::nvdisp_pushbuf::tests::composition_encoding_matches_update_composition_c3 ... ok
test result: ok. 1 passed; 0 failed; 0 ignored; 0 measured; 2101 filtered out; finished in 0.00s
```

## What the first run measured

The first run failed on TRANSPARENT: the expectation was written as 0x1100, which is TRANSPARENT in
the no-match half. Under the KAPI shape the no-match half is always OPAQUE, so it contributes
src_no_match = ONE (1 << 4) = 0x10 for every mode, and TRANSPARENT contributes only the match half,
dst_match = ONE (1 << 8) = 0x100. The measured value 0x110 is what the source produces; the
expectation was corrected, not the encoding.

The script's first run also read the field shifts as the high bit of each high:low definition, and
the first regex matched the constant-alpha asserts instead of the expected table; both were fixed
before the measured run above.

## Not covered

The xEmulatedSurfaceMemoryFormats override in UpdateCompositionC3 (nvkms-evo3.c:4800-4825) changes
the match/no-match factors to K1 / NEG_K1 for formats in that set. The set comes from the display
netlist, which the model has no source for, so the override is not implemented and not tested here.

The pushed method values are not readable from user space or from the guest, so the encoding is
verified offline only. The guest run (drm-plane-properties.sh) measures the property attachment, which
is unchanged by this work.
