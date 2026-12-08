"""Engine messages: names with their category and type numbers, and who builds or handles them.

A message class has a static prototype object {method table, category u32 at +8, type u32 at +0xC};
entry 0 of its method table returns its TypeInfo, so the name can be read from the type dump.
Message handlers compare the type (and sometimes the category) with constants.

Usage (needs build/dump from tools/re/dump.py):
    python tools/re/msgs.py build                 writes build/dump/messages.json
    python tools/re/msgs.py find WORD...          messages whose name contains every word
    python tools/re/msgs.py who NAME              code that builds NAME or compares with its type
"""
import json
import struct
import sys

import numpy as np

from img import BASE, CODE, SIZE, ROOT, data, func, inside, type_names, u32, u64

OUT = ROOT / "build/dump/messages.json"
# The image's executable range, including the message constructors that sit above .xcode.
EXEC = (CODE[0], min(BASE + SIZE, 0x145800000))


def build():
    names = type_names()
    found = {}
    for a in range(0x142600000, 0x142C00000, 8):
        vt = u64(a)
        if not (0x141D00000 <= vt < 0x142300000):
            continue
        f0 = u64(vt)
        if not (EXEC[0] <= f0 < EXEC[1]):
            continue
        code = data[f0 - BASE:f0 - BASE + 8]
        if code[:3] != b"\x48\x8d\x05" or code[7] != 0xC3:  # lea rax, [rip + x]; ret
            continue
        t = f0 + 7 + struct.unpack_from("<i", code, 3)[0]
        name = names.get(t, "")
        if not name.endswith("Message"):
            continue
        category, kind = u32(a + 8), u32(a + 12)
        if category or kind:
            found[name[5:]] = {"prototype": hex(a), "methods": hex(vt), "category": hex(category), "type": hex(kind)}
    OUT.write_text(json.dumps(found, indent=1, sort_keys=True))
    print(f"{len(found)} messages written to {OUT}")


def load():
    return json.loads(OUT.read_text())


_targets = None


def rip_targets():
    """For every byte of executable code, the address a rip-relative 32-bit field there would point to."""
    global _targets
    if _targets is None:
        c = np.frombuffer(data, dtype=np.uint8)[EXEC[0] - BASE:EXEC[1] - BASE]
        rel = (c[:-3].astype(np.uint32) | (c[1:-2].astype(np.uint32) << 8) | (c[2:-1].astype(np.uint32) << 16)
               | (c[3:].astype(np.uint32) << 24)).astype(np.int32).astype(np.int64)
        _targets = (c, rel + np.arange(len(rel), dtype=np.int64) + (EXEC[0] + 4))
    return _targets


def refs_anywhere(target):
    """Code addresses (over the whole executable range) whose rip-relative field points to target."""
    _, t = rip_targets()
    return [EXEC[0] + int(i) for i in np.nonzero(t == target)[0]]


def calls_anywhere(target):
    c, t = rip_targets()
    return [EXEC[0] + int(i) - 1 for i in np.nonzero(t == target)[0] if c[int(i) - 1] in (0xE8, 0xE9)]


def immediates(value):
    """Code addresses where the 32-bit value appears (compares, moves)."""
    needle = struct.pack("<I", value)
    hits, o = [], EXEC[0] - BASE - 1
    while True:
        o = data.find(needle, o + 1, EXEC[1] - BASE)
        if o < 0:
            return hits
        hits.append(BASE + o)


def who(name):
    m = load()[name]
    methods, kind = int(m["methods"], 16), int(m["type"], 16)
    print(f"{name}: category {m['category']} type {m['type']} methods {m['methods']} prototype {m['prototype']}")
    for a in refs_anywhere(methods):
        print(f"  uses its method table (constructor): {a:#x} in {func(a) or 0:#x}; called from "
              f"{[(hex(c), hex(func(c) or 0)) for c in calls_anywhere(func(a) or a)][:8]}")
    for a in immediates(kind):
        print(f"  type constant at {a:#x} in {func(a) or 0:#x}")


if __name__ == "__main__":
    command, args = sys.argv[1], sys.argv[2:]
    if command == "build":
        build()
    elif command == "find":
        for k, v in sorted(load().items()):
            if all(w.lower() in k.lower() for w in args):
                print(k, v["category"], v["type"])
    elif command == "who":
        who(args[0])
