"""Read and write the memory of the game started by `lab run`, through the rig's memory socket."""
import json
import socket
import struct

from .lab import MEMORY

IMAGE = 0x140000000  # the game's executable is always loaded here (no ASLR)


class Memory:
    def __init__(self, path=MEMORY):
        self.socket = socket.socket(socket.AF_UNIX)
        try:
            self.socket.connect(str(path))
        except OSError:
            raise ValueError("Sem acesso à memória: o jogo precisa ter sido aberto por lab run") from None
        self.stream = self.socket.makefile("rwb")
        self.pid = None

    def close(self):
        self.stream.close()
        self.socket.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def ask(self, **request):
        self.stream.write(json.dumps(request).encode() + b"\n")
        self.stream.flush()
        head = json.loads(self.stream.readline())
        if not head["ok"]:
            raise OSError(head["error"])
        self.pid = head["pid"]
        return self.stream.read(head["size"])

    def maps(self):
        """Mapped regions as (start, end, permissions, file)."""
        regions = []
        for line in self.ask(op="maps").decode(errors="replace").splitlines():
            parts = line.split(None, 5)
            start, end = (int(x, 16) for x in parts[0].split("-"))
            regions.append((start, end, parts[1], parts[5] if len(parts) > 5 else ""))
        return regions

    def read(self, address, size):
        """Exactly `size` bytes, or OSError when part of the range is not mapped."""
        data = self.ask(op="read", address=address, size=size)
        if len(data) != size:
            raise OSError(f"Leitura incompleta em {address:#x}: {len(data)} de {size} bytes")
        return data

    def read_sparse(self, address, size, page=0x1000):
        """`size` bytes with unreadable pages left as zeros."""
        try:
            return self.read(address, size)
        except OSError:
            if size <= page:
                return bytes(size)
        half = (size // 2 + page - 1) // page * page
        return self.read_sparse(address, half, page) + self.read_sparse(address + half, size - half, page)

    def write(self, address, data):
        self.ask(op="write", address=address, data=bytes(data).hex())

    def unpack(self, address, layout):
        return struct.unpack("<" + layout, self.read(address, struct.calcsize("<" + layout)))

    def u8(self, address):
        return self.read(address, 1)[0]

    def u16(self, address):
        return self.unpack(address, "H")[0]

    def u32(self, address):
        return self.unpack(address, "I")[0]

    def u64(self, address):
        return self.unpack(address, "Q")[0]

    def text(self, address, limit=256):
        """Zero-terminated string, or None when the address is not readable."""
        try:
            data = self.read_sparse(address, limit)
        except OSError:
            return None
        return data.split(b"\0", 1)[0].decode("latin-1")
