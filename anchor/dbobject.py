"""Typed Frostbite DbObject trees (toc, sb) that serialize back byte for byte."""
import struct

LIST, DICT, BOOL, STRING, INT32, INT64, FLOAT, DOUBLE, GUID, SHA1, BLOB = 1, 2, 6, 7, 8, 9, 11, 12, 15, 16, 19
FIXED = {BOOL: 1, INT32: 4, INT64: 8, FLOAT: 4, DOUBLE: 8, GUID: 16, SHA1: 20}
ANONYMOUS = 0x80


def varint(n):
    out = bytearray()
    while n > 0x7F:
        out.append(n & 0x7F | 0x80)
        n >>= 7
    out.append(n)
    return bytes(out)


def read_varint(data, p):
    result = shift = 0
    while True:
        b = data[p]
        p += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return result, p


class Node:
    """One entry. Containers hold a list of nodes; every other type keeps its raw payload."""
    __slots__ = ("tag", "name", "value")

    def __init__(self, tag, name, value):
        self.tag, self.name, self.value = tag, name, value

    @property
    def kind(self):
        return self.tag & 0x1F

    def get(self, key):
        """Child of a dict by case-insensitive name, or None."""
        key = key.lower()
        return next((c for c in self.value if c.name.lower() == key), None)

    def __getitem__(self, key):
        node = self.get(key)
        if node is None:
            raise KeyError(key)
        return node

    def flag(self, key):
        node = self.get(key)
        return node is not None and node.py()

    def py(self):
        kind = self.kind
        if kind == BOOL:
            return self.value != b"\0"
        if kind == STRING:
            return self.value.rstrip(b"\0").decode("utf-8")
        if kind == INT32:
            return struct.unpack("<i", self.value)[0]
        if kind == INT64:
            return struct.unpack("<q", self.value)[0]
        if kind in (LIST, DICT):
            raise TypeError("container")
        return self.value

    def dump(self):
        head = bytes([self.tag]) + (b"" if self.tag & ANONYMOUS else self.name.encode("utf-8") + b"\0")
        kind = self.kind
        if kind in (LIST, DICT):
            body = b"".join(child.dump() for child in self.value) + b"\0"
            return head + varint(len(body)) + body
        if kind in (STRING, BLOB):
            return head + varint(len(self.value)) + self.value
        return head + self.value


def load(data, p=0):
    """Parse the node at p. Returns (node, position after it)."""
    tag = data[p]
    p += 1
    kind = tag & 0x1F
    name = ""
    if not tag & ANONYMOUS:
        end = data.index(b"\0", p)
        name = bytes(data[p:end]).decode("utf-8")
        p = end + 1
    if kind in (LIST, DICT):
        size, p = read_varint(data, p)
        end = p + size
        children = []
        while data[p]:
            child, p = load(data, p)
            children.append(child)
        if p + 1 != end:
            raise ValueError(f"DbObject container ends at {p + 1}, declared {end}")
        return Node(tag, name, children), end
    if kind in (STRING, BLOB):
        size, p = read_varint(data, p)
    elif kind in FIXED:
        size = FIXED[kind]
    else:
        raise ValueError(f"unknown DbObject type {kind} at {p - 1}")
    return Node(tag, name, bytes(data[p:p + size])), p + size


def string(name, text):
    return Node(STRING, name, text.encode("utf-8") + b"\0")


def int32(name, value):
    return Node(INT32, name, struct.pack("<i", value))


def int64(name, value):
    return Node(INT64, name, struct.pack("<q", value))


def boolean(name, value):
    return Node(BOOL, name, b"\1" if value else b"\0")


def sha1(name, digest):
    if len(digest) != 20:
        raise ValueError("sha1 must be 20 bytes")
    return Node(SHA1, name, bytes(digest))


def container(kind, name, children, anonymous=False):
    return Node(kind | (ANONYMOUS if anonymous else 0), name, list(children))
