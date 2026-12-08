"""Name the hashes in DAI logs and code.

Frostbite identifies messages, message categories, entity events and many other things by the
djb2-xor hash of a name (hash = hash * 33 ^ byte, from 5381): a message's type (+0xC) is the hash of
its class name ("PaperdollSpawnPaperdollMessage" = A459F355), its category (+8) the hash of the
category ("Paperdoll" = 38E42778), an entity event the hash of the event ("OnSpawned" = C2311CDE).

Usage:
  names.py HASH...        name each hash (hex, with or without 0x)
  names.py --log FILE     print FILE with every 8-digit hex word that is a known hash followed by its name
  names.py --find TEXT    hash TEXT

Names come from build/dump/types.json (every reflected type, plus each message class's category: the
leading words of its name) and build/dump/strings.txt (strings in the exe: event and property names).
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def djb2(text):
    value = 5381
    for byte in text.encode():
        value = ((value * 33) ^ byte) & 0xFFFFFFFF
    return value


def table():
    names = set()
    types = ROOT / "build/dump/types.json"
    if types.is_file():
        for entry in json.loads(types.read_text()):
            name = entry.get("name")
            if not name:
                continue
            names.add(name)
            if name.endswith("Message"):  # categories: the leading CamelCase words
                words = re.findall(r"[A-Z][a-z0-9]*|[A-Z]+(?![a-z])", name[: -len("Message")])
                for i in range(1, len(words)):
                    names.add("".join(words[:i]))
    strings = ROOT / "build/dump/strings.txt"
    if strings.is_file():
        for line in strings.read_text(errors="replace").splitlines():
            head, _, rest = line.partition(" ")
            text = rest.strip() if re.fullmatch(r"(?:0x)?[0-9a-fA-F]+", head) else line.strip()
            if 2 < len(text) < 80 and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_.:/ -]*", text):
                names.add(text)
    # Entity event and graph node names live in the game data, not in the exe: the ones met so far.
    names.update(["Spawn", "Unspawn", "Query", "OnSpawned", "OnUnspawned", "UnspawnPaperdoll", "Start", "Stop", "Show", "Hide",
                  "EnterScreen", "ExitScreen", "Setup", "Enable", "Disable", "Activate", "Deactivate", "In", "Out"])
    found = {}
    for name in sorted(names, key=len):  # the shortest name wins a collision
        found.setdefault(djb2(name), name)
    return found


def main(argv):
    if not argv:
        print(__doc__)
        return 1
    if argv[0] == "--find":
        print(f"{djb2(' '.join(argv[1:])):08x}")
        return 0
    known = table()
    if argv[0] == "--log":
        word = re.compile(r"\b(?:0x)?([0-9a-fA-F]{8})\b")
        for line in Path(argv[1]).read_text(errors="replace").splitlines():
            print(word.sub(lambda m: f"{m.group(0)}[{known[int(m.group(1), 16)]}]" if int(m.group(1), 16) in known else m.group(0), line))
        return 0
    for arg in argv:
        value = int(arg, 16)
        print(f"{value:08x} {known.get(value, '?')}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
