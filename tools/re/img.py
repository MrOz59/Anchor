"""Helpers over a memory dump of the game image: read values, find references, disassemble.

The executable is encrypted on disk, so analysis works on a dump taken from the running game:
    python -m anchor.lab run &            (wait for the title screen)
    python tools/re/dump.py                 writes build/dump/image.bin and build/dump/types.json
Needs numpy, and capstone for dis() and flow().
"""
import struct
import numpy as np

BASE = 0x140000000
ROOT = __import__("pathlib").Path(__file__).resolve().parents[2]
DUMP = ROOT / "build/dump/image.bin"
data = open(DUMP, "rb").read()
SIZE = len(data)
CODE = (BASE + 0x2ece000, BASE + 0x4bce000)
q = np.frombuffer(data[:SIZE // 8 * 8], dtype="<u8")


def inside(va):
    return BASE <= va < BASE + SIZE


def u8(va): return data[va - BASE]
def u16(va): return struct.unpack_from("<H", data, va - BASE)[0]
def u32(va): return struct.unpack_from("<I", data, va - BASE)[0]
def i32(va): return struct.unpack_from("<i", data, va - BASE)[0]
def u64(va): return struct.unpack_from("<Q", data, va - BASE)[0]


def cstr(va, limit=200):
    if not inside(va):
        return None
    o = va - BASE
    end = data.find(b"\0", o, o + limit)
    if end < 0:
        return None
    try:
        return data[o:end].decode("ascii")
    except UnicodeDecodeError:
        return None


def refs(va):
    """Addresses of aligned qwords that hold va."""
    return [BASE + int(i) * 8 for i in np.nonzero(q == va)[0]]


def hexdump(va, n=0x60):
    for i in range(0, n, 16):
        print(f"  {va + i:#x}: {u64(va + i):016x} {u64(va + i + 8):016x}")


# --- code helpers ---
import bisect
import json

_code = np.frombuffer(data, dtype=np.uint8)[CODE[0] - BASE:CODE[1] - BASE]
_rel = (_code[:-3].astype(np.uint32) | (_code[1:-2].astype(np.uint32) << 8) | (_code[2:-1].astype(np.uint32) << 16)
        | (_code[3:].astype(np.uint32) << 24)).astype(np.int32).astype(np.int64)
_target = _rel + np.arange(len(_rel), dtype=np.int64) + (CODE[0] + 4)
del _rel

_pd = np.frombuffer(data, dtype="<u4", count=0x1b7000 // 12 * 3, offset=0x2b36000).reshape(-1, 3)
_pd = _pd[_pd[:, 0] != 0]
FUNCS = sorted(set(int(x) + BASE for x in _pd[:, 0]))
FUNC_END = {int(b) + BASE: int(e) + BASE for b, e, _ in _pd}


def func(va):
    """Start of the pdata range that contains va (a function or a chunk of one)."""
    i = bisect.bisect_right(FUNCS, va) - 1
    if i >= 0 and va < FUNC_END[FUNCS[i]]:
        return FUNCS[i]
    return None


def xrefs(target, slack=(0, 1, 4)):
    """Code addresses whose rip-relative displacement resolves to target. Returns [(disp address, function)]."""
    found = []
    for extra in slack:
        for i in np.nonzero(_target == target - extra)[0]:
            va = CODE[0] + int(i)
            found.append((va, func(va)))
    return sorted(set(found))


def callers(target):
    """Call/jmp rel32 sites that go to target: [(instruction address, function)]."""
    out = []
    for i in np.nonzero(_target == target)[0]:
        i = int(i)
        if i and _code[i - 1] in (0xE8, 0xE9):
            va = CODE[0] + i - 1
            out.append((va, func(va)))
    return out


_names = None


def type_names():
    global _names
    if _names is None:
        _names = {}
        for t in json.load(open(ROOT / "build/dump/types.json")):
            _names[t["address"]] = "type:" + str(t["name"])
            _names[t["info"]] = "typedata:" + str(t["name"])
    return _names


def describe(va):
    """Short note on what an address is: string, type info, function."""
    if not inside(va):
        return ""
    names = type_names()
    if va in names:
        return names[va]
    if CODE[0] <= va < CODE[1]:
        f = func(va)
        return f"code{'' if f == va else ' in ' + hex(f) if f else ''}"
    s = cstr(va)
    if s and len(s) >= 3 and all(32 <= ord(c) < 127 for c in s):
        return repr(s[:60])
    p = u64(va) if va + 8 <= BASE + SIZE else 0
    if inside(p):
        if p in names:
            return "-> " + names[p]
        if CODE[0] <= p < CODE[1]:
            return f"-> code {p:#x}"
        s = cstr(p)
        if s and len(s) >= 3 and all(32 <= ord(c) < 127 for c in s):
            return "-> " + repr(s[:50])
    return ""


def dis(start, end=None, limit=400):
    """Print disassembly from start to end (default: end of its pdata range), with notes on addresses."""
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    if end is None:
        end = FUNC_END.get(start) or start + 0x200
    count = 0
    for ins in md.disasm(data[start - BASE:end - BASE], start):
        note = ""
        for op in ins.operands:
            if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
                t = ins.address + ins.size + op.mem.disp
                note = f"  ; {t:#x} {describe(t)}"
            elif op.type == capstone.x86.X86_OP_IMM and inside(op.imm) and ins.mnemonic in ("call", "jmp"):
                note = f"  ; {describe(op.imm)}" if func(op.imm) != func(ins.address) else ""
            elif op.type == capstone.x86.X86_OP_IMM and inside(op.imm):
                note = f"  ; {describe(op.imm)}"
        print(f"{ins.address:#x}  {ins.mnemonic:7} {ins.op_str}{note}")
        count += 1
        if count >= limit:
            print("...")
            break


def flow(start, end=None, limit=3000, quiet=False, extra=()):
    """Disassemble a function by following its branches, so junk bytes between blocks are skipped.

    Prints in address order. Returns the instructions as [(address, mnemonic, op_str, note)].
    """
    import capstone
    from capstone import x86
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    if end is None:
        end = FUNC_END.get(start) or start + 0x400
    seen = {}
    work = [start, *extra]
    while work and len(seen) < limit:
        pc = work.pop()
        while start <= pc < end and pc not in seen:
            ins = next(md.disasm(data[pc - BASE:pc - BASE + 16], pc), None)
            if ins is None:
                break
            note = ""
            for op in ins.operands:
                if op.type == x86.X86_OP_MEM and op.mem.base == x86.X86_REG_RIP:
                    t = ins.address + ins.size + op.mem.disp
                    note = f"  ; {t:#x} {describe(t)}"
                elif op.type == x86.X86_OP_IMM and inside(op.imm):
                    if ins.mnemonic == "call" or not (start <= op.imm < end):
                        note = f"  ; {describe(op.imm)}"
            seen[pc] = (pc, ins.mnemonic, ins.op_str, note)
            if ins.mnemonic.startswith("j"):
                op = ins.operands[0]
                if op.type == x86.X86_OP_IMM:
                    work.append(op.imm)
                if ins.mnemonic == "jmp":
                    break
            elif ins.mnemonic in ("ret", "int3"):
                break
            pc += ins.size
    out = [seen[k] for k in sorted(seen)]
    if not quiet:
        prev_end = None
        for (a, m, o, n) in out:
            print(f"{a:#x}  {m:7} {o}{n}")
    return out
