"""Dump the running game's image and its type table. Run it with the game started by `lab run`.

Writes build/dump/image.bin (the decrypted image) and build/dump/types.json (every reflected type
of the engine: classes with field names, offsets and types; enums with their values).
"""
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from anchor.memory import IMAGE, Memory  # noqa: E402

IMAGE_SIZE = 0x64AB000
(ROOT / "build/dump").mkdir(parents=True, exist_ok=True)
with Memory(ROOT / "build/lab.sock") as memory:
    (ROOT / "build/dump/image.bin").write_bytes(memory.read_sparse(IMAGE, IMAGE_SIZE, 0x10000))

from img import *  # noqa: E402,F401,F403  (reads the dump just written)

CODES = ["Void", "DbObject", "ValueType", "Class", "Array", "FixedArray", "String", "CString", "Enum", "FileRef",
         "Boolean", "Int8", "Uint8", "Int16", "Uint16", "Int32", "Uint32", "Int64", "Uint64", "Float32", "Float64",
         "Guid", "SHA1", "ResourceRef"]

seed = BASE + 0x2de23c0  # ClassInfo of ServerSettings
# go back to the head of the list
node = seed
back = 0


def is_type(p):
    return inside(p) and inside(u64(p)) and inside(u64(u64(p))) and cstr(u64(u64(p))) is not None


while True:
    prev = [r - 8 for r in refs(node) if is_type(r - 8)]
    if not prev:
        break
    node = prev[0]
    back += 1
head = node
print("head", hex(head), "steps back", back)
types = {}
order = []
node = head
while node and inside(node):
    info = u64(node)
    name = cstr(u64(info))
    flags = u16(info + 8)
    code = (flags >> 4) & 0x1F
    entry = {"address": node, "info": info, "name": name, "flags": flags, "kind": CODES[code] if code < len(CODES) else code,
             "size": u16(info + 10), "module": cstr(u64(u64(info + 0x10))) if inside(u64(info + 0x10)) else None,
             "alignment": u8(info + 0x18), "field_count": u8(info + 0x19), "runtime_id": u16(node + 0x10)}
    types[node] = entry
    order.append(node)
    node = u64(node + 8)
print(len(order), "types")
for t in types.values():
    info = t["info"]
    kind = t["kind"]
    if kind in ("Class", "ValueType"):
        if kind == "Class":
            sup = u64(info + 0x20)
            t["super"] = types[sup]["name"] if sup in types and sup != t["address"] else None
            t["create"] = u64(info + 0x28)
            fields = u64(info + 0x30)
            t["default_instance"] = u64(t["address"] + 0x20)
            t["class_id"] = u16(t["address"] + 0x28)
        else:
            t["default_value"] = u64(info + 0x20)
            fields = u64(info + 0x28)
        out = []
        for i in range(t["field_count"]):
            f = fields + i * 0x18
            if not inside(f):
                break
            ft = u64(f + 0x10)
            out.append({"name": cstr(u64(f)), "flags": u16(f + 8), "offset": u16(f + 10),
                        "type": types[ft]["name"] if ft in types else hex(ft)})
        t["fields"] = out
    elif kind == "Enum":
        fields = u64(info + 0x20)
        out = []
        for i in range(t["field_count"]):
            f = fields + i * 0x18
            if not inside(f):
                break
            out.append({"name": cstr(u64(f)), "value": u64(f + 0x10)})
        t["values"] = out
    elif kind == "Array":
        el = u64(info + 0x20)
        t["element"] = types[el]["name"] if el in types else hex(el)
json.dump([types[n] for n in order], open(ROOT / "build/dump/types.json", "w"), indent=1)
from collections import Counter
print(Counter(t["kind"] for t in types.values()))
