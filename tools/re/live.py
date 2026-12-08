"""Helpers over the live game's memory (needs the game started by lab run)."""
import struct
import sys

import numpy as np

ROOT = __import__("pathlib").Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from anchor.memory import Memory  # noqa: E402

mem = Memory(ROOT / "build/lab.sock")


def regions(max_size=1 << 31):
    """Private writable regions that can hold game objects."""
    for start, end, perms, name in mem.maps():
        if perms.startswith("rw") and end - start <= max_size and start < 0x7f0000000000 and not name.startswith("["):
            if name and not name.lower().endswith(".exe"):
                continue
            yield start, end


def scan(values, align=8):
    """Addresses of qwords equal to any of values, over the whole writable memory. Returns {value: [addresses]}."""
    wanted = np.array(sorted(values), dtype=np.uint64)
    found = {int(v): [] for v in wanted}
    for start, end in regions():
        pos = start
        while pos < end:
            size = min(end - pos, 64 << 20)
            try:
                block = mem.read(pos, size)
            except OSError:
                block = mem.read_sparse(pos, size)
            q = np.frombuffer(block[:len(block) // 8 * 8], dtype="<u8")
            hits = np.nonzero(np.isin(q, wanted))[0]
            for i in hits:
                found[int(q[i])].append(pos + int(i) * 8)
            pos += size
    return found


def u64(a): return mem.u64(a)
def u32(a): return mem.u32(a)
def u8(a): return mem.u8(a)


def dump(address, size=0x100):
    block = mem.read(address, size)
    for i in range(0, size, 16):
        a, b = struct.unpack_from("<QQ", block, i)
        print(f"  +{i:#05x}: {a:016x} {b:016x}")
