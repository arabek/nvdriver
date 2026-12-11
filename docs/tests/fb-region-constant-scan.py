#!/usr/bin/env python3
"""FB region constant sweep (see fb-region-constant-scan.md).

Linear-sweeps the extracted ga10x GSP-RM inner ELF and reports every site where a
target quantity is formed. RISC-V builds a 32-bit constant as `lui` (upper 20
bits) plus a 12-bit addend, so `lui r, 0x2800` is the 40,960 KiB quantity
(0x2800000), not the immediate 0x2800000; both readings are reported.

The sweep has to skip undecodable bytes: the loader maps file offset 0 at the
image base, so the ELF header itself sits in the sweep and capstone's generator
stops at the first bad byte (that is why the first scans reported 0 hits).

Usage (from the repo root):
  python3 docs/tests/fb-region-constant-scan.py <image> <target_hex> [target_hex ...]
  python3 docs/tests/fb-region-constant-scan.py <image> context <vaddr_hex> [count]

The `context` mode decodes forward from a hit and walks back to the nearest
stack-frame prologue (`c.addi sp, -N` then `c.sdsp s0, 0(sp)`) so the enclosing
procedure can be read from its start.
"""
import sys
import capstone

BASE = 0x1000000
PATH = sys.argv[1]

cs = capstone.Cs(capstone.CS_ARCH_RISCV, capstone.CS_MODE_RISCV64 | capstone.CS_MODE_RISCVC)
cs.detail = True
buf = open(PATH, "rb").read()

def sign12(v):
    return v - 0x1000 if v >= 0x800 else v

def context(target, count):
    start = target
    for off in range(target - BASE, max(0, target - BASE - 400), -2):
        w = buf[off:off + 2]
        if len(w) < 2:
            continue
        lo = w[0] | (w[1] << 8)
        if (lo & 0xE000) == 0x1000 and ((lo >> 2) & 0x1F) == 2:            # c.addi rd, -N with rd == sp
            nxt = buf[off + 2:off + 4]
            if len(nxt) >= 2:
                n2 = nxt[0] | (nxt[1] << 8)
                if (n2 & 0xE000) == 0x2000 and ((n2 >> 7) & 0x7) == 0 and ((n2 >> 2) & 0x1F) == 2:
                    start = BASE + off                                    # c.sdsp s0, 0(sp)
                    break
    print("frame start guess 0x%x (site 0x%x)" % (start, target))
    n = 0
    for ins in cs.disasm(buf[start - BASE:start - BASE + 200], start):
        print("%x: %s %s%s" % (ins.address, ins.mnemonic, ins.op_str, "  <--" if ins.address == target else ""))
        n += 1
        if n >= count:
            break

if len(sys.argv) > 2 and sys.argv[2] == "context":
    context(int(sys.argv[3], 16), int(sys.argv[4]) if len(sys.argv) > 4 else 30)
    sys.exit(0)

targets = [int(x, 16) for x in sys.argv[2:]]
hits = {t: [] for t in targets}
known = {}

i = 0
n = 0
while i < len(buf):
    ins = next(cs.disasm(buf[i:i + 10], BASE + i), None)
    if ins is None:
        i += 2
        continue
    n += 1
    ops = ins.operands
    if ins.mnemonic == "lui" and len(ops) == 2 and ops[1].type == 2 and (ops[1].imm << 12) in targets:
        hits[ops[1].imm << 12].append("%x: %s %s (formed value)" % (ins.address, ins.mnemonic, ins.op_str))
    for op in ops:
        if op.type == 2 and op.imm in targets:
            hits[op.imm].append("%x: %s %s" % (ins.address, ins.mnemonic, ins.op_str))
        elif op.type == 3:
            mem = op.mem
            base = getattr(mem, "base", 0)
            disp = getattr(mem, "disp", 0)
            if base in known and (known[base] + disp) in targets:
                hits[known[base] + disp].append("%x: %s %s (base %x + %x)" % (ins.address, ins.mnemonic, ins.op_str, known[base], disp))
    if len(ops) == 2 and ops[0].type == 1 and ops[1].type == 2:
        if ins.mnemonic in ("li", "li64", "mv", "lui"):
            known[ops[0].reg] = ops[1].imm << 12 if ins.mnemonic == "lui" else ops[1].imm
    elif len(ops) == 3 and ops[0].type == 1 and ops[1].type == 1 and ops[2].type == 2:
        if ops[1].reg in known:
            v = known[ops[1].reg] + sign12(ops[2].imm)
            if v in targets:
                hits[v].append("%x: %s %s (from lui %x)" % (ins.address, ins.mnemonic, ins.op_str, known[ops[1].reg]))
            known[ops[0].reg] = v
    i += ins.size

print("image: %s (%d bytes swept from 0x%x)" % (PATH, len(buf), BASE))
print("instructions decoded: %d" % n)
for t in targets:
    h = hits[t]
    print("target 0x%x -> %d sites" % (t, len(h)))
    for x in h[:40]:
        print("  " + x)
