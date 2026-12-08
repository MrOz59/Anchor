"""Usage: x.py str TEXT | xref ADDR | callers ADDR | dis ADDR [END] | flow ADDR [END]"""
import sys
from img import *
cmd, args = sys.argv[1], sys.argv[2:]
if cmd == "str":
    needle = args[0].encode() + b"\0"
    o = -1
    while True:
        o = data.find(needle, o + 1)
        if o < 0:
            break
        if o == 0 or data[o - 1] == 0:
            va = BASE + o
            print(f"{va:#x} {args[0]!r}: data refs {[hex(r) for r in refs(va)][:8]} code refs {[(hex(a), hex(f or 0)) for a, f in xrefs(va)][:12]}")
elif cmd == "xref":
    t = int(args[0], 16)
    for a, f in xrefs(t):
        print(f"{a:#x} in {f or 0:#x}")
    print("data:", [hex(r) for r in refs(t)][:20])
elif cmd == "callers":
    t = int(args[0], 16)
    for a, f in callers(t):
        print(f"{a:#x} in {f or 0:#x}")
elif cmd == "dis":
    dis(int(args[0], 16), int(args[1], 16) if len(args) > 1 else None, limit=int(args[2]) if len(args) > 2 else 400)
elif cmd == "flow":
    flow(int(args[0], 16), int(args[1], 16) if len(args) > 1 else None)
