"""Dump the image of a running game of any build, for tools/re/signatures.py to check its signatures on.

    python tools/re/dump_image.py [memory socket] [output]
The socket is the one of the session that started the game (default build/lab.sock, see
anchor/lab.py); the output defaults to build/dump-<build>/image.bin, the build read from the
game folder's version.json when given as third argument, else from the image's timestamp.
Wait for the title screen first: a protected build's code is only decrypted once it runs.
"""
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from anchor.memory import IMAGE, Memory  # noqa: E402

socket_path = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build/lab.sock"
with Memory(socket_path) as memory:
    head = memory.read(IMAGE, 0x1000)
    pe = struct.unpack_from("<I", head, 0x3C)[0]
    timestamp = struct.unpack_from("<I", head, pe + 8)[0]
    size = struct.unpack_from("<I", head, pe + 24 + 56)[0]
    if len(sys.argv) > 3:
        build = json.loads(Path(sys.argv[3]).read_text())["build"]
    else:
        build = f"{timestamp:08x}"
    out = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / f"build/dump-{build}/image.bin"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(memory.read_sparse(IMAGE, size, 0x10000))
print(f"{out}: image of {size:#x} bytes, timestamp {timestamp:#x}")
