# FB region constant sweep (`fb-region-constant-scan.py`)

**Source:** [`fb-region-constant-scan.py`](fb-region-constant-scan.py) — linear-sweeps the extracted ga10x
GSP-RM inner ELF (`tmp/rea/fw09.elf`, the image REA admits as `RISCV:LE:64:default:gcc`) and reports every site
where a target quantity is formed as an immediate, as `lui` + 12-bit addend, or as a displacement over a
`lui`-formed base. `context` mode reads a hit in place.

**What it verifies:** whether the row builder can be reached from the NVKV key ids — i.e. whether the key ids
appear as code constants at all — and where the 40,960 KiB quantity appears.

**How to run:**
```sh
python3 docs/tests/fb-region-constant-scan.py tmp/rea/fw09.elf 0x1011 0x1012 0x1013 0x2800000
python3 docs/tests/fb-region-constant-scan.py tmp/rea/fw09.elf context 0x1954262 14
```

**Expected:** if the builder is in the image, the key ids or the quantity appear as code constants.

**Measured 2026-12-11** (output of the first command):

```text
image: tmp/rea/fw09.elf (13627392 bytes swept from 0x1000000)
instructions decoded: 4741466
target 0x1011 -> 1 sites
  154931e: lui a6, 0x1011
target 0x1012 -> 6 sites
  12118c8: j 0x1012
  139b574: j 0x1012
  14f7eba: j 0x1012
  17fe8f4: j 0x1012
  18e69d6: j 0x1012
  1977324: j 0x1012
target 0x1013 -> 0 sites
target 0x2800000 -> 4 sites
  1052d0e: lui a5, 0x2800 (formed value)
  1116ae8: lui a0, 0x2800 (formed value)
  16fa594: lui a5, 0x2800 (formed value)
  1954262: lui s9, 0x2800 (formed value)
```

Reading the hits: the `0x1011` site forms `0x1011000`, which is an address, not the key; the six `0x1012`
sites are branch targets; `0x1013` has none. So no FB region key id is a code constant anywhere in the image,
and the key ids in `src/nvidia/src/profile/v620_85_02/keys.rs` are established from the decoded answer, not
from the code that emits it. The 40,960 KiB quantity is a code constant at exactly four sites.

None of the four is attributable: `procedure_address` refuses all four with the explicit source coordinates
(`file-offset:0x52d0e`, `0x6fa594`, `0x116ae8`, `0x954262`) — "no procedure starts at or contains that
address", which is the same `not_in_procedure` coverage the earlier attempt reported. What each site does,
read with `context` mode:

- `0x1052d0e` and `0x16fa594` — the same shape: form `(0x2800001 << 12)`, store it as a u64 at `0x118(s1)` and
  `102` (`0x66`) as a u32 at `0x120(s1)`, then call. A packed word into a struct, not a base/limit/tag triple.
- `0x1116ae8` — compares a register against `0x28001E0`, i.e. the quantity plus `0x1E0`.
- `0x1954262` — stores the plain `0x2800000` as a u32 in a stack local at `-0x248(s0)`, next to `0xDEAF60` at
  `-0x260(s0)` and `0x100` at `-0x220(s0)`, then dispatches through a vtable (`c.jalr a7`, `a7 = 0(s1)`).

Nothing there names a region, a tag or a row, so the sweep cannot establish the builder and the 40,960 KiB stays
**unattributed** (record: [fb-region-info.md](fb-region-info.md)).

**Gotcha that made the first scans read 0:** the loader maps file offset 0 at the image base, so the ELF header
itself is inside the sweep and capstone's generator stops at the first undecodable byte. The sweep has to skip
bad bytes two at a time (RVC granularity) and report `lui` immediates as the value they form (`lui r, 0x2800` =
`0x2800000`), not as the immediate. With that, the same targets give the numbers above.
