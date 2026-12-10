"""Signatures for every game address the DLL uses, so that it finds them in other builds.

Reads a mod's addresses from the .gaddr section of its built DLL (every word there that falls inside
the game's image) and the reference build's memory image (build/dump/image.bin, see img.py), and
writes the mod's signatures.inc, whose rows are explained in native/shared/scan.h.

Patterns are whole instructions of one function (the exception table, .pdata, gives where each
function starts and ends; the padding between functions differs from build to build). The bytes
that depend on where code and data sit (rel32 and rel8 of branches, RIP-relative disp32, imm64
inside the image) are wildcards. Each pattern occurs exactly once in the reference image.

Images of other builds (build/dump-*/image.bin, taken from the running game the same way) make the
signatures better: the functions of the two builds are paired by the sequence of their sizes (the
same source, linked in the same order), which gives where each address should be in the other
build. A pattern is kept only if it also occurs once there and finds that address.

    make -C native && build/venv/bin/python tools/re/signatures.py [mod DLL] [signatures.inc] && make -C native test
(by default Anchor's: build/native/mods/Anchor/Anchor.dll and native/mods/anchor/signatures.inc)
A summary goes to build/signatures-report.txt.
"""
from collections import Counter, defaultdict
import difflib
import re
import struct
import sys
from pathlib import Path

import numpy as np
from capstone import CS_ARCH_X86, CS_GRP_BRANCH_RELATIVE, CS_GRP_JUMP, CS_GRP_RET, CS_MODE_64, Cs
from capstone.x86 import X86_OP_MEM, X86_REG_RIP

ROOT = Path(__file__).resolve().parents[2]
REFERENCE = ROOT / "build/dump/image.bin"
OTHERS = sorted(p for p in (ROOT / "build").glob("dump-*/image.bin"))
DLL = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build/native/mods/Anchor/Anchor.dll"
OUT = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "native/mods/anchor/signatures.inc"
REPORT = ROOT / "build/signatures-report.txt"

BASE = 0x140000000
REFERENCE_SIZE = 0x64AB000
MAX_LENGTH = 96
MIN_LITERAL = 12
MIN_RUN = 4
LIKENESS = 0.9       # how alike code found in another build must be when the pairing cannot place it
MAX_SITES = 16        # referring instructions tried per address
WANTED = 3            # alternatives kept per address
OFFSET_REACH = 0x1000
TAILS = (0, 1, 2, 4)  # bytes after a disp32 in its instruction (none, imm8, imm16, imm32)

AT, RELATIVE, OFFSET, POINTER, HOLDER = 0, 1, 2, 3, 4
NAMES = {AT: "at", RELATIVE: "relative", OFFSET: "offset", POINTER: "pointer", HOLDER: "holder"}
DERIVED = (OFFSET, POINTER, HOLDER)

md = Cs(CS_ARCH_X86, CS_MODE_64)
md.detail = True


def is_rip_relative(insn):
    return insn.disp_size == 4 and any(op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP for op in insn.operands)


def is_relative_branch(insn):
    return insn.imm_size in (1, 4) and CS_GRP_BRANCH_RELATIVE in insn.groups


def ends_flow(insn):
    if CS_GRP_RET in insn.groups or insn.mnemonic == "int3":
        return True
    return CS_GRP_JUMP in insn.groups and insn.mnemonic == "jmp"


class Instruction:
    __slots__ = ("va", "size", "bytes", "mask", "field", "flow_end")

    def __init__(self, insn, end):
        self.va, self.size, self.bytes = insn.address, insn.size, bytes(insn.bytes)
        mask = [1] * insn.size
        self.field = None  # offset of the rel32/disp32 field
        if is_rip_relative(insn):
            mask[insn.disp_offset:insn.disp_offset + 4] = [0] * 4
            self.field = insn.disp_offset
        if is_relative_branch(insn):
            mask[insn.imm_offset:insn.imm_offset + insn.imm_size] = [0] * insn.imm_size
            if insn.imm_size == 4:
                self.field = insn.imm_offset
        if insn.imm_size == 8:
            value = int.from_bytes(insn.bytes[insn.imm_offset:insn.imm_offset + 8], "little")
            if BASE <= value < end:
                mask[insn.imm_offset:insn.imm_offset + 8] = [0] * 8
        self.mask = mask
        self.flow_end = ends_flow(insn)


class Image:
    """A build's memory image: bytes, an index of its 4-byte windows, and its functions."""

    def __init__(self, path):
        self.path = path
        self.data = path.read_bytes()
        self.size = len(self.data)
        self.end = BASE + self.size
        self.array = np.frombuffer(self.data, dtype=np.uint8)
        words = (self.array[:-3].astype(np.uint32) | self.array[1:-2].astype(np.uint32) << 8
                 | self.array[2:-1].astype(np.uint32) << 16 | self.array[3:].astype(np.uint32) << 24)
        self.order = np.argsort(words, kind="stable").astype(np.int32)
        self.keys = words[self.order]
        del words
        self.starts, self.ends = self.function_table()
        self.code_start = int(self.starts[0])
        self.listing = {}

    def function_table(self):
        pe = struct.unpack_from("<I", self.data, 0x3C)[0]
        rva, size = struct.unpack_from("<II", self.data, pe + 24 + 112 + 3 * 8)
        entries = np.frombuffer(self.data, dtype="<u4", count=size // 12 * 3, offset=rva).reshape(-1, 3)
        good = (entries[:, 0] >= 0x1000) & (entries[:, 0] < entries[:, 1]) & (entries[:, 1] < self.size)
        entries = entries[good]
        return entries[:, 0].astype(np.int64) + BASE, entries[:, 1].astype(np.int64) + BASE

    def function(self, va):
        i = int(np.searchsorted(self.starts, va, side="right")) - 1
        return i if i >= 0 and va < self.ends[i] else None

    def instructions(self, index):
        """The function's instructions, decoded from its start (up to the first byte that does not decode)."""
        if index not in self.listing:
            start, end = int(self.starts[index]), int(self.ends[index])
            code = self.data[start - BASE:end - BASE]
            self.listing[index] = [Instruction(i, self.end) for i in md.disasm(code, start)]
        return self.listing[index]

    def find_all(self, pattern, mask):
        """Every offset where the masked pattern occurs (None if it has no 4 literal bytes in a row)."""
        best = self.rarest_window(pattern, mask)
        if best is None:
            return None
        low, high, k = best
        hits = np.sort(self.order[low:high].astype(np.int64)) - k
        hits = hits[(hits >= 0) & (hits + len(pattern) <= self.size)]
        for i, (b, m) in enumerate(zip(pattern, mask)):
            if m and len(hits):
                hits = hits[self.array[hits + i] == b]
        return hits

    def rarest_window(self, pattern, mask):
        best = None
        for k in range(len(pattern) - 3):
            if not (mask[k] and mask[k + 1] and mask[k + 2] and mask[k + 3]):
                continue
            # As the index's own type: a Python int would make numpy convert the whole index each time.
            key = np.uint32(pattern[k] | pattern[k + 1] << 8 | pattern[k + 2] << 16 | pattern[k + 3] << 24)
            low = int(np.searchsorted(self.keys, key, side="left"))
            high = int(np.searchsorted(self.keys, key, side="right"))
            if best is None or high - low < best[1] - best[0]:
                best = (low, high, k)
        return best

    def i32(self, va):
        return struct.unpack_from("<i", self.data, va - BASE)[0]

    def holders(self, value):
        """The 8-byte-aligned places of the image that hold `value`."""
        if not hasattr(self, "words"):
            self.words = np.frombuffer(self.data[:self.size // 8 * 8], dtype="<u8")
        return (np.nonzero(self.words == value)[0] * 8 + BASE).tolist()

    def u64(self, va):
        return struct.unpack_from("<Q", self.data, va - BASE)[0]


def references_in_dll():
    """The game addresses the DLL holds in its .gaddr section."""
    dll = DLL.read_bytes()
    pe = struct.unpack_from("<I", dll, 0x3C)[0]
    count = struct.unpack_from("<H", dll, pe + 6)[0]
    table = pe + 24 + struct.unpack_from("<H", dll, pe + 20)[0]
    for i in range(count):
        name, virtual_size, _, raw_size, raw = struct.unpack_from("<8sIIII", dll, table + 40 * i)
        if name.rstrip(b"\0") == b".gaddr":
            size = min(virtual_size, raw_size)
            words = struct.unpack_from(f"<{size // 8}Q", dll, raw)
            return sorted({w for w in words if BASE <= w < BASE + REFERENCE_SIZE})
    sys.exit(f"{DLL} has no .gaddr section: build it first (make -C native)")


# --- Pairing the functions of two builds ---------------------------------------------------------

def close(a, b):
    """Sizes of the same function in two builds: equal, or a few bytes apart (padding and small changes)."""
    return abs(a - b) <= max(8, min(a, b) // 16)


def pair_functions(a, b, run=4, reach=64):
    """{function of a: function of b}, walking both lists in step (the same source, linked in the same
    order) and resynchronising on `run` functions of close sizes in a row after a difference."""
    sa, sb = (a.ends - a.starts).tolist(), (b.ends - b.starts).tolist()
    pairs, i, j = {}, 0, 0
    while i < len(sa) and j < len(sb):
        if close(sa[i], sb[j]):
            pairs[i] = j
            i, j = i + 1, j + 1
            continue
        found = None
        for d in range(1, reach):
            for di in range(d + 1):
                dj = d - di
                if i + di + run <= len(sa) and j + dj + run <= len(sb) and \
                        all(close(sa[i + di + k], sb[j + dj + k]) for k in range(run)):
                    found = (di, dj)
                    break
            if found:
                break
        if not found:
            i, j = i + 1, j + 1
            continue
        i, j = i + found[0], j + found[1]
    return pairs


def shape(insn):
    """What an instruction does, without where things sit: its bytes with the wildcards blanked."""
    return bytes(b if m else 0 for b, m in zip(insn.bytes, insn.mask))


class Pairing:
    """The functions, then the instructions, of the reference build paired with another build's."""

    def __init__(self, reference, other):
        self.reference, self.other = reference, other
        self.functions = pair_functions(reference, other)
        self.instructions = {}

    def instruction_map(self, f):
        if f not in self.instructions:
            g = self.functions[f]
            mine, theirs = self.reference.instructions(f), self.other.instructions(g)
            matcher = difflib.SequenceMatcher(None, [shape(i) for i in mine], [shape(i) for i in theirs], autojunk=False)
            mapping = {}
            for block in matcher.get_matching_blocks():
                for k in range(block.size):
                    mapping[mine[block.a + k].va] = theirs[block.b + k]
            self.instructions[f] = mapping
        return self.instructions[f]

    def instruction(self, va):
        """The other build's instruction for the reference build's instruction at `va`, or None."""
        f = self.reference.function(va)
        if f is None or f not in self.functions:
            return None
        return self.instruction_map(f).get(va)


# --- Where code refers to an address -------------------------------------------------------------

def scan_fields(image):
    """For every byte offset of the code, the address its rel32/disp32 would lead to (no tail), chunk by chunk."""
    first, last, step = image.code_start - BASE, image.size - 4, 1 << 22
    a = image.array
    for chunk in range(first, last, step):
        at = np.arange(chunk, min(chunk + step, last), dtype=np.int64)
        word = (a[at].astype(np.int64) | a[at + 1].astype(np.int64) << 8
                | a[at + 2].astype(np.int64) << 16 | a[at + 3].astype(np.int64) << 24)
        word -= (word & 0x80000000) << 1
        yield at, BASE + at + 4 + word


def reference_sites(image, targets):
    """{target: [(instruction address, field offset, instruction length)]} for the instructions whose
    rel32 or disp32 field leads to each target."""
    wanted = {}
    for t in targets:
        for tail in TAILS:
            wanted.setdefault(t - tail, []).append((t, tail))
    keys = np.array(sorted(wanted), dtype=np.int64)
    found = defaultdict(set)
    for at, points in scan_fields(image):
        hit = np.isin(points, keys)
        for p, point in zip(at[hit].tolist(), points[hit].tolist()):
            for target, tail in wanted[point]:
                site = instruction_with_field(image, BASE + p, tail, target)
                if site:
                    found[target].add(site)
    return {t: sorted(s) for t, s in found.items()}


def instruction_with_field(image, field, tail, target):
    f = image.function(field)
    if f is None:
        return None
    for insn in image.instructions(f):
        if insn.va <= field < insn.va + insn.size:
            if insn.field is not None and insn.va + insn.field == field and insn.size == insn.field + 4 + tail \
                    and insn.va + insn.size + image.i32(field) == target:
                return (insn.va, insn.field, insn.size)
            return None
    return None


# --- Patterns -------------------------------------------------------------------------------------

def windows(listing, i):
    """Runs of whole instructions around listing[i], shortest first, never past the end of the flow."""
    found = []
    for lo in range(i, max(-1, i - 16), -1):
        if lo < i and listing[lo].flow_end:
            break
        for hi in range(lo, min(len(listing), lo + 32)):
            length = listing[hi].va + listing[hi].size - listing[lo].va
            if length > MAX_LENGTH:
                break
            if hi >= i:
                found.append((length, i - lo, lo, hi + 1))
            if listing[hi].flow_end and hi >= i:
                break
    found.sort()
    return found


def assemble(listing, lo, hi):
    pattern, mask = [], []
    for insn in listing[lo:hi]:
        pattern += list(insn.bytes)
        mask += insn.mask
    return pattern, mask


def longest_run(mask):
    best, run = 0, 0
    for m in mask:
        run = run + 1 if m else 0
        best = max(best, run)
    return best


def text(pattern, mask):
    return " ".join(f"{b:02X}" if m else "??" for b, m in zip(pattern, mask))


class Builder:
    def __init__(self, reference, others):
        self.reference = reference
        self.others = others  # [(image, pairing, expected {reference address: address there})]

    def rows_around(self, va, kind, target):
        """The shortest row whose pattern holds the instruction at `va` (the target itself for "at",
        an instruction that refers to the target for "relative"). Returns (row verified on every image
        or None, row for the reference image only or None)."""
        listing = code_listing(self.reference, va)
        index = next((k for k, insn in enumerate(listing) if insn.va == va), None)
        if index is None:
            return None, None
        fallback = None
        for length, back, lo, hi in windows(listing, index):
            pattern, mask = assemble(listing, lo, hi)
            if sum(mask) < MIN_LITERAL or longest_run(mask) < MIN_RUN:
                continue
            hits = self.reference.find_all(pattern, mask)
            if hits is None or len(hits) != 1:
                continue
            start, insn = listing[lo].va, listing[index]
            if kind == AT:
                a, b = va - start, 0
            else:
                a, b = insn.va + insn.field - start, insn.va + insn.size - start
            row = (target, kind, a, b, 0, text(pattern, mask), self.reference.rarest_window(pattern, mask)[2] + 1)
            if fallback is None:
                fallback = row
            everywhere = True
            for image, _, expected in self.others:
                there = image.find_all(pattern, mask)
                if there is None or len(there) != 1:
                    everywhere = False
                    break
                begin = BASE + int(there[0])
                got = begin + a if kind == AT else begin + b + image.i32(begin + a)
                if expected.get(target) is not None and got != expected[target]:
                    everywhere = False
                    break
                # Code the pairing could not place: what is found must look like the reference's.
                if expected.get(target) is None and is_code(self.reference, target) and \
                        similarity(self.reference, image, target, got) < LIKENESS:
                    everywhere = False
                    break
            if everywhere:
                return row, fallback
        return None, fallback


def is_code(image, va):
    return va >= image.code_start


def code_listing(image, va):
    """The instructions around `va`: its function's, or for code outside the exception table, those
    from `va` to the end of its flow."""
    f = image.function(va)
    if f is not None:
        return image.instructions(f)
    if not is_code(image, va):
        return []
    listing = []
    o = va - BASE
    for i in md.disasm(image.data[o:o + MAX_LENGTH], va):
        listing.append(Instruction(i, image.end))
        if listing[-1].flow_end:
            break
    return listing


def spread(sites, count):
    if len(sites) <= count:
        return sites
    return [sites[i * len(sites) // count] for i in range(count)]


def build_rows(builder, references, sites):
    """Rows for each target: verified ones when any (up to WANTED, from different functions), else
    reference-only ones. Returns (rows, verified targets, unverified targets, missing targets)."""
    rows, verified, unverified, missing = [], set(), set(), []
    for n, target in enumerate(references):
        good, fallback, places = [], [], set()
        if is_code(builder.reference, target):
            g, f = builder.rows_around(target, AT, target)
            if g:
                good.append(g)
            elif f:
                fallback.append(f)
        for address, field, length in spread(sites.get(target, []), MAX_SITES):
            if len(good) >= WANTED:
                break
            f = builder.reference.function(address)
            if f in places:
                continue
            g, fb = builder.rows_around(address, RELATIVE, target)
            if g:
                good.append(g)
                places.add(f)
            elif fb and len(fallback) < WANTED:
                fallback.append(fb)
        if good:
            rows += good
            verified.add(target)
        elif fallback:
            rows += fallback
            unverified.add(target)
        else:
            missing.append(target)
        if n % 100 == 99:
            print(f"  {n + 1}/{len(references)}", flush=True)
    return rows, verified, unverified, missing


# --- Expected addresses in the other builds --------------------------------------------------------

def expected_addresses(pairing, references, sites):
    """Where each reference address should be in the other build, from the paired functions and
    instructions: code directly, data through what the paired instructions refer to, method tables
    through their entries."""
    reference, other = pairing.reference, pairing.other
    expected = {}
    for target in references:
        if reference.function(target) is not None:
            insn = pairing.instruction(target)
            if insn is not None:
                expected[target] = insn.va
            continue
        there = method_table_in_other(pairing, target)
        if there is not None:
            expected[target] = there
            continue
        votes = Counter()
        for address, field, length in sites.get(target, []):
            insn = pairing.instruction(address)
            if insn is not None and insn.field is not None and insn.size - insn.field == length - field:
                votes[insn.va + insn.size + other.i32(insn.va + insn.field)] += 1
        if votes:
            expected[target] = votes.most_common(1)[0][0]
    return expected


def method_table_in_other(pairing, table):
    """Where a method table should be in the other build: the one place whose first entries are the
    paired functions of its entries in the reference build."""
    reference, other = pairing.reference, pairing.other
    entries = []
    for k in range(4):
        value = reference.u64(table + 8 * k)
        insn = pairing.instruction(value) if BASE <= value < reference.end else None
        if insn is None:
            break
        entries.append(insn.va)
    if len(entries) < 2:
        return None
    words = np.frombuffer(other.data[:other.code_start - BASE], dtype="<u8")
    places = (np.nonzero(words == entries[0])[0] * 8 + BASE).tolist()
    places = [p for p in places if all(other.u64(p + 8 * k) == e for k, e in enumerate(entries))]
    return places[0] if len(places) == 1 else None


# --- Offsets and pointers for data no code refers to ----------------------------------------------

def referenced_below(image, targets):
    """For each target, the addresses below it (within OFFSET_REACH) that code refers to, closest first."""
    best = defaultdict(set)
    lows = np.array(sorted(targets), dtype=np.int64)
    for at, points in scan_fields(image):
        i = np.searchsorted(lows, points, side="right")
        near = i < len(lows)
        near[near] &= lows[i[near]] - points[near] <= OFFSET_REACH
        for p, point, k in zip(at[near].tolist(), points[near].tolist(), i[near].tolist()):
            for tail in TAILS:
                pointed = point + tail
                above = [int(t) for t in lows[k:k + 64] if pointed < t <= pointed + OFFSET_REACH]
                if above and not all(pointed in best[t] for t in above) and \
                        instruction_with_field(image, BASE + p, tail, pointed):
                    for t in above:
                        best[t].add(pointed)
    return {t: sorted(b, reverse=True)[:8] for t, b in best.items()}


def pointer_row(image, target, patterned):
    words = np.frombuffer(image.data[:image.code_start - BASE], dtype="<u8")
    for place in (np.nonzero(words == target)[0] * 8 + BASE).tolist():
        i = np.searchsorted(patterned, place, side="right") - 1
        if i >= 0 and place - int(patterned[i]) <= OFFSET_REACH:
            base = int(patterned[i])
            return (target, POINTER, place - base, 0, base, "", 0)
    return None


def holder_candidates(reference, target):
    """(slot offset, function) for the first slots of a method table whose function no other place holds."""
    found = []
    for k in range(16):
        value = reference.u64(target + 8 * k)
        if not BASE <= value < reference.end or not is_code(reference, value):
            break  # past the end of the table
        f = reference.function(value)
        if f is not None and int(reference.starts[f]) != value:
            continue
        if reference.holders(value) == [target + 8 * k]:
            found.append((8 * k, value))
    return found


def data_backups(builder, references, verified, unverified, missing, rows, notes):
    """Checked rows for data whose patterns are not checked on every image: the table that alone holds
    one of its functions (holder), or an offset from a near reference that is checked. Each must find,
    on every other image, the address the paired functions give."""
    reference = builder.reference
    needy = [t for t in references if not is_code(reference, t) and (t in unverified or t in missing)]
    if not needy:
        return []
    candidates = {t: holder_candidates(reference, t) for t in needy}
    functions = sorted({f for found in candidates.values() for _, f in found})
    function_sites = reference_sites(reference, functions) if functions else {}
    function_rows, function_verified, _, _ = build_rows(builder, functions, function_sites)
    by_function = defaultdict(list)
    for row in function_rows:
        by_function[row[0]].append(row)
    added, used = [], set()
    for target in needy:
        for slot, f in candidates[target]:
            if f not in function_verified:
                continue
            ok = True
            for image, pairing, expected in builder.others:
                there = pairing.instruction(f)
                there = there.va if there is not None else resolve(image, by_function[f]).get(f)
                places = image.holders(there) if isinstance(there, int) else []
                if len(places) != 1 or (target in expected and places[0] - slot != expected[target]):
                    ok = False
                    break
            if ok:
                if f not in used:
                    added += by_function[f]
                    used.add(f)
                added.append((target, HOLDER, slot, 0, f, "", 0))
                notes[target] = f"holder: the table whose +{slot:#x} alone holds {f:#x}"
                break
        if target in notes:
            continue
        near = sorted((abs(b - target), b) for b in verified if reference.function(b) is None and 0 < abs(b - target) <= 0x100)
        for _, base in near:
            if all(target in expected and base in expected and expected[base] + target - base == expected[target]
                   for _, _, expected in builder.others):
                added.append((target, OFFSET, target - base, 0, base, "", 0))
                notes[target] = f"offset {target - base:#x} from {base:#x} (checked)"
                break
    for target in list(missing):
        if target in notes:
            missing.remove(target)
    return added


def code_backups(builder, references, verified, unverified, missing, rows, notes):
    """For code outside the exception table without checked patterns (method-table entries): read it from
    a table that holds it, near a reference with checked patterns. What it finds on the other images must
    look like the reference's code."""
    reference = builder.reference
    patterned = np.array(sorted(verified), dtype=np.int64)
    added = []
    for target in references:
        if not is_code(reference, target) or reference.function(target) is not None or target in verified:
            continue
        for place in reference.holders(target):
            if place >= reference.code_start:
                continue
            i = int(np.searchsorted(patterned, place, side="right")) - 1
            if i < 0 or place - int(patterned[i]) > OFFSET_REACH:
                continue
            base = int(patterned[i])
            base_rows = [r for r in rows if r[0] == base]
            ok = True
            for image, _, _ in builder.others:
                there = resolve(image, base_rows).get(base)
                if not isinstance(there, int) or similarity(reference, image, target, image.u64(there + place - base)) < LIKENESS:
                    ok = False
                    break
            if ok:
                added.append((target, POINTER, place - base, 0, base, "", 0))
                notes[target] = f"pointer at {base:#x} + {place - base:#x} (checked)"
                break
    for target in list(missing):
        if target in notes:
            missing.remove(target)
    return added


def slots_alike(reference, image, target, found, count=4):
    """For a method table (or a slot in one): whether the first entries found in the other image lead to
    code like the reference's entries. None when the target holds no code pointers."""
    seen = 0
    for k in range(count):
        mine, theirs = reference.u64(target + 8 * k), image.u64(found + 8 * k)
        if not (BASE <= mine < reference.end and is_code(reference, mine)):
            break
        if similarity(reference, image, mine, theirs) < LIKENESS:
            return False
        seen += 1
    return True if seen else None


def similarity(reference, image, target, found, count=12):
    """How alike the instructions at `target` (reference) and `found` (other image) are, 0 to 1."""
    def shapes(img, va):
        # Mnemonics and operands, without branch targets and without large constants: the copy
        # protection writes small constants as two large ones that differ from build to build.
        out = []
        if BASE <= va < img.end - 96:
            o = va - BASE
            for i in md.disasm(img.data[o:o + 96], va, count):
                operands = "" if CS_GRP_BRANCH_RELATIVE in i.groups else re.sub(r"0x[0-9a-f]{5,}", "#", i.op_str)
                out.append(i.mnemonic + " " + operands)
                if ends_flow(i):
                    break
        return out
    a, b = shapes(reference, target), shapes(image, found)
    return difflib.SequenceMatcher(None, a, b, autojunk=False).ratio() if a and b else 0.0


# --- The runtime's rule ---------------------------------------------------------------------------

def resolve(image, rows):
    """native/shared/scan.cpp's rule over an image: {reference: address, "disagree" or None}."""
    by_reference = defaultdict(list)
    for row in rows:
        by_reference[row[0]].append(row)
    result = {}
    for reference, group in by_reference.items():
        got = set()
        for _, kind, a, b, _, pattern, _ in group:
            if kind in DERIVED:
                continue
            tokens = pattern.split()
            hits = image.find_all([0 if t == "??" else int(t, 16) for t in tokens], [t != "??" for t in tokens])
            if hits is not None and len(hits) == 1:
                start = BASE + int(hits[0])
                got.add(start + a if kind == AT else start + b + image.i32(start + a))
        result[reference] = got.pop() if len(got) == 1 else ("disagree" if got else None)
    for _ in range(4):
        for reference, group in by_reference.items():
            if result.get(reference) is not None:
                continue
            for _, kind, a, _, base, _, _ in group:
                if kind not in DERIVED or not isinstance(result.get(base), int):
                    continue
                if kind == HOLDER:
                    places = image.holders(result[base])
                    if len(places) != 1:
                        continue
                    result[reference] = places[0] - a
                elif kind == POINTER:
                    result[reference] = image.u64(result[base] + a)
                else:
                    result[reference] = result[base] + a
                break
    return result


def main():
    references = references_in_dll()
    reference = Image(REFERENCE)
    print(f"{len(references)} addresses; reference image {REFERENCE.relative_to(ROOT)}", flush=True)
    sites = reference_sites(reference, references)
    others = []
    for path in OTHERS:
        other = Image(path)
        pairing = Pairing(reference, other)
        expected = expected_addresses(pairing, references, sites)
        print(f"{path.relative_to(ROOT)}: {len(other.starts)} functions, {len(pairing.functions)} paired; "
              f"{len(expected)} of {len(references)} addresses located", flush=True)
        others.append((other, pairing, expected))

    builder = Builder(reference, others)
    rows, verified, unverified, missing = build_rows(builder, references, sites)

    notes = {}
    backups = data_backups(builder, references, verified, unverified, missing, rows, notes)
    backups += code_backups(builder, references, verified, unverified, missing, rows, notes)
    # Their patterns did not hold on every image: a checked backup replaces them.
    replaced = {r[0] for r in backups if r[1] in DERIVED and r[0] in unverified}
    rows = [r for r in rows if not (r[0] in replaced and r[1] not in DERIVED)] + backups

    # Data no code refers to: an offset from the nearest address below it that code does refer to.
    orphans = [t for t in missing if not is_code(reference, t)]
    if orphans:
        below = referenced_below(reference, orphans)
        extra = sorted({b for bases in below.values() for b in bases if b not in references})
        extra_sites = reference_sites(reference, extra) if extra else {}
        helpers = {}
        for target in orphans:
            for base in below.get(target, []):
                if base not in references:
                    if base not in helpers:
                        helpers[base] = build_rows(builder, [base], extra_sites)[0]
                    if not helpers[base]:
                        continue
                    base_rows = helpers[base]
                elif base in missing:
                    continue
                else:
                    base_rows = [r for r in rows if r[0] == base]
                # Where the other images say the target is, the offset must lead there too.
                if any(target in expected and resolve(image, base_rows).get(base) != expected[target] - (target - base)
                       for image, _, expected in others):
                    continue
                if base not in references:
                    rows += [r for r in base_rows if r not in rows]
                rows.append((target, OFFSET, target - base, 0, base, "", 0))
                notes[target] = f"offset {target - base:#x} from {base:#x}"
                missing.remove(target)
                break
    patterned = np.array(sorted({r[0] for r in rows if r[1] not in DERIVED}), dtype=np.int64)
    for target in list(missing):
        row = pointer_row(reference, target, patterned)
        if row:
            rows.append(row)
            notes[target] = f"pointer at {row[4]:#x} + {row[2]:#x}"
            missing.remove(target)

    rows.sort(key=lambda r: (r[0], r[1] in DERIVED))
    checked = ", checked on " + ", ".join(str(p.relative_to(ROOT)) for p in OTHERS) if OTHERS else ""
    lines = [f"// Generated by tools/re/signatures.py from build/dump/image.bin (reference build 922724){checked}. Do not edit."]
    for target, kind, a, b, base, pattern, anchor in rows:
        lines.append(f'{{{target:#X}, {kind}, {a}, {b}, {base:#X}, "{pattern}", {anchor}}},  // {NAMES[kind]}'
                     .replace("0X", "0x"))
    OUT.write_text("\n".join(lines) + "\n")

    report = [f"{len(references)} addresses, {len(rows)} rows ({dict(Counter(NAMES[r[1]] for r in rows))}); "
              f"{len(verified)} with rows checked on every image, {len(unverified)} on the reference only",
              f"not covered ({len(missing)}): " + " ".join(f"{t:#x}" for t in missing),
              "offsets and pointers (they assume the data around them is laid out as in the reference build): "
              + "; ".join(f"{t:#x} {v}" for t, v in sorted(notes.items()))]
    wrong_reference = {t: v for t, v in resolve(reference, rows).items() if v != t}
    report.append(f"reference image: {len(wrong_reference)} wrong "
                  + " ".join(f"{t:#x}->{v}" for t, v in sorted(wrong_reference.items())))
    for image, _, expected in others:
        result = resolve(image, rows)
        found = {t: v for t, v in result.items() if isinstance(v, int)}
        # Data the pairing placed elsewhere, or not at all, is still right when its entries match.
        alike = {t for t in references if t in found and not is_code(reference, t)
                 and slots_alike(reference, image, t, found[t])}
        good = [t for t in references if t in found and (expected.get(t) == found[t] or t in alike)]
        unknown = [t for t in references if t in found and t not in expected and t not in alike]
        wrong = [t for t in references if t in found and t in expected and expected[t] != found[t] and t not in alike]
        failed = [t for t in references if t not in found]
        report += [f"{image.path.relative_to(ROOT)}: {len(good)} found where expected or with matching method-table "
                   f"entries, {len(unknown)} found "
                   f"(nothing to compare with), {len(wrong)} WRONG, {len(failed)} not found",
                   "  wrong: " + " ".join(f"{t:#x}->{found[t]:#x} (expected {expected[t]:#x}"
                                          + (f", likeness {similarity(reference, image, t, found[t]):.2f} against "
                                             f"{similarity(reference, image, t, expected[t]):.2f}" if t >= reference.code_start else "")
                                          + ")" for t in wrong),
                   "  not found: " + " ".join(f"{t:#x}" for t in failed),
                   "  unchecked (code: likeness of the found instructions to the reference's): "
                   + " ".join(f"{t:#x}" + (f" ({similarity(reference, image, t, found[t]):.2f})"
                                          if t >= reference.code_start else "") for t in unknown)]
    REPORT.write_text("\n".join(report) + "\n")
    print("\n".join(line[:700] for line in report))
    if wrong_reference or missing:
        sys.exit(1)


if __name__ == "__main__":
    main()
