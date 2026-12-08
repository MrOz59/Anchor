"""Append graph nodes to self-describing DAI EBX v2 assets without renumbering stock objects."""
import struct
import zlib
from collections import defaultdict

from .vendor.offlinekeep.ebx import Ebx, PRIMS, T_ARRAY, T_BOOL, T_ENUM, T_INHERITED, T_STRUCT

HEADER = struct.Struct("<4I6H3I")
CLASS = struct.Struct("<IiBBHHH")
FIELD = struct.Struct("<IHHII")
ARRAY = struct.Struct("<IIi")


def pad(data, alignment):
    data.extend(bytes(-len(data) % alignment))


class Asset(Ebx):
    def __init__(self, raw):
        super().__init__(raw)
        self.objects = self.read_all()
        self.header = list(HEADER.unpack_from(raw))
        imports_end = 64 + 32 * self.header[3]
        self.prefix = raw[:imports_end]
        fields_start = imports_end + self.header[9]
        self.names = raw[imports_end:fields_start].rstrip(b"\0").split(b"\0")
        classes_start = fields_start + len(self.fields) * FIELD.size
        self.field_defs = list(FIELD.iter_unpack(raw[fields_start:classes_start]))
        classes_end = classes_start + len(self.classes) * CLASS.size
        self.class_defs = list(CLASS.iter_unpack(raw[classes_start:classes_end]))

    def matching(self, kind):
        return [o for o in self.objects if o["$type"] == kind]

    def one(self, kind, **values):
        matches = [o for o in self.matching(kind) if all(o.get(k) == v for k, v in values.items())]
        if len(matches) != 1:
            raise ValueError(f"{kind} {values}: expected one object, found {len(matches)}")
        return matches[0]

    def field(self, index, name):
        cls, base = self.bases[index]
        while True:
            desc = self.classes[cls]
            fields = self.fields[desc["fidx"]:desc["fidx"] + desc["fcount"]]
            for field in fields:
                if field["name"] == name:
                    return base + field["off"], field
            parent = next((f for f in fields if f["type"] == T_INHERITED), None)
            if parent is None:
                raise ValueError(f"{self.objects[index]['$type']} has no field {name}")
            cls = parent["ref"]


class Editor:
    def __init__(self, asset):
        self.asset = asset
        self.names = list(asset.names)
        self.field_defs = list(asset.field_defs)
        self.class_defs = list(asset.class_defs)
        self.class_ids = {c["name"]: i for i, c in enumerate(asset.classes) if c["name"] != "array"}
        self.instances = list(asset.instances)
        self.arrays = list(asset.arrays)
        self.array_bytes = bytearray(asset.d[asset.arrays_off:])
        cls, pos = asset.bases[-1]
        self.body = bytearray(asset.d[asset.data_off:pos + asset.classes[cls]["size"]])
        self.new_count = 0
        self.extended = defaultdict(bytearray)
        self.replaced = {}
        self.stable_ids = {o["StableSaveId"] & 0x1ffffff for o in asset.objects if "StableSaveId" in o}

    def import_class(self, donor, index):
        if donor is self.asset:
            return index
        cls = donor.classes[index]
        name = cls["name"]
        if name in self.class_ids:
            return self.class_ids[name]
        if name == "array":
            raise ValueError("Cannot import an anonymous array type")
        h, start, count, align, typ, size, extra = donor.class_defs[index]
        copied = []
        for j in range(start, start + count):
            field = donor.fields[j]
            fh, ft, ref, off, second = donor.field_defs[j]
            if field["type"] in (T_INHERITED, T_STRUCT, T_ARRAY, T_ENUM) and cls["type"] != T_ENUM:
                ref = self.import_class(donor, ref)
            copied.append((fh, ft, ref, off, second))
            self.add_name(field["name"])
        self.add_name(name)
        dest = len(self.class_defs)
        self.class_defs.append((h, len(self.field_defs), count, align, typ, size, extra))
        self.field_defs.extend(copied)
        self.class_ids[name] = dest
        return dest

    def add_name(self, name):
        raw = name.encode()
        if raw not in self.names:
            self.names.append(raw)

    def new_array(self, array_class, data, stride):
        if len(data) % stride:
            raise ValueError("Malformed array")
        count = len(data) // stride
        pad(self.array_bytes, 4)
        self.array_bytes.extend(struct.pack("<I", count))
        self.arrays.append((len(self.array_bytes), count, array_class))
        self.array_bytes.extend(data)
        return len(self.arrays) - 1

    def extend_array(self, obj, name, data):
        self.extended[obj["$index"], name].extend(data)

    def replace_array(self, obj, name, data):
        """Give a stock object's array field entirely new contents."""
        self.replaced[obj["$index"], name] = bytes(data)

    def unique_id(self, label):
        value = zlib.crc32((self.asset.objects[0]["Name"] + "/" + label).encode())
        if value & 0x1ffffff in self.stable_ids:
            raise ValueError(f"Entity ID collision for {label}")
        self.stable_ids.add(value & 0x1ffffff)
        return value

    def clone(self, donor, obj, *, label=None, arrays=None, **values):
        idx = obj["$index"]
        cls_idx, base = donor.bases[idx]
        cls = donor.classes[cls_idx]
        dest = self.import_class(donor, cls_idx)
        raw = bytearray(donor.d[base:base + cls["size"]])
        if label:
            stable = self.unique_id(label)
            values.update(StableSaveId=stable, Flags=(obj["Flags"] & 0xfe000000) | (stable & 0x1ffffff))
        for name, value in values.items():
            pos, field = donor.field(idx, name)
            typ = field["type"]
            if typ == T_BOOL:
                fmt = "?"
            elif typ == T_ENUM:
                fmt = "i"
            else:
                fmt = PRIMS[typ]
            struct.pack_into("<" + fmt, raw, pos - base, value)
        for name, payload in (arrays or {}).items():
            pos, field = donor.field(idx, name)
            if donor is not self.asset or field["type"] != T_ARRAY:
                raise ValueError(f"Unsupported array clone: {name}")
            ref = self.new_array(field["ref"], payload, 4)
            struct.pack_into("<I", raw, pos - base, ref)
        pad(self.body, cls["align"])
        self.body.extend(raw[8:] if cls["align"] == 4 else raw)
        self.instances.append((dest, 1, False))
        i = len(self.asset.objects) + self.new_count
        self.new_count += 1
        return i

    def encode(self):
        a = self.asset
        if self.extended.keys() & self.replaced.keys():
            raise ValueError("Array both extended and replaced")
        for (idx, name), extra in [*self.extended.items(), *self.replaced.items()]:
            pos, field = a.field(idx, name)
            array_class = a.classes[field["ref"]]
            member = a.fields[array_class["fidx"]]
            stride = a.classes[member["ref"]]["size"] if member["type"] == T_STRUCT else 4
            source = b""
            if (idx, name) in self.extended:
                off, count, _ = a.arrays[struct.unpack_from("<I", a.d, pos)[0]]
                start = a.arrays_off + off
                source = a.d[start:start + count * stride]
            ref = self.new_array(field["ref"], source + extra, stride)
            struct.pack_into("<I", self.body, pos - a.data_off, ref)
        pad(self.body, 16)
        names = bytearray(b"\0".join(self.names) + b"\0")
        pad(names, 16)
        result = bytearray(a.prefix) + names
        for field in self.field_defs:
            result.extend(FIELD.pack(*field))
        for cls in self.class_defs:
            result.extend(CLASS.pack(*cls))
        for cls, count, _ in self.instances:
            result.extend(struct.pack("<HH", cls, count))
        pad(result, 16)
        for array in self.arrays:
            result.extend(ARRAY.pack(*array))
        pad(result, 16)
        h = list(a.header)
        h[1] = len(result)
        h[4] = len(self.instances)
        h[6:10] = [len({row[0] for row in self.instances}), len(self.class_defs), len(self.field_defs), len(names)]
        h[11:13] = [len(self.arrays), len(self.body)]
        result.extend(a.d[a.strings_off:a.data_off])
        result.extend(self.body)
        result.extend(self.array_bytes)
        pad(result, 16)
        h[2] = len(result) - h[1]
        HEADER.pack_into(result, 0, *h)
        return bytes(result)
