"""Write the data tree the game loads with -dataPath: patched toc/sb, one new cas archive and its catalog.

Mirrors what Frosty Mod Manager generates for Dragon Age Inquisition. Stock game files are only read;
everything that is unchanged is symlinked into the new tree.
"""
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import shutil
import struct

from . import dbobject as db
from .vendor.offlinekeep.compression import decompress_frostbite
from .vendor.offlinekeep.fbmod import MAGIC, PROFILE, TYPE_EBX, VERSION
from .vendor.offlinekeep.gamefs import Game

BASE = Path("Data")
PATCH = Path("Update/Patch/Data")
MARKER = "anchor.json"
PACK_NAME = "Anchor"
TOC_MAGIC = b"\x00\xD1\xCE\x03"  # plain container: 556-byte header, then the DbObject
TOC_HEADER = 0x22C
CAT_MAGIC = b"NyanNyanNyanNyan"
CAS_ENTRY = 0xFACE0FF0


@dataclass(frozen=True)
class Resource:
    name: str
    sha1: bytes
    original_size: int
    data: bytes  # Frostbite block-compressed, exactly as stored in a cas archive

    @property
    def needle(self):
        return self.name.encode() + b"\0"


def read_fbmod(raw):
    """Returns (Frostbite head, [Resource]) for a version 5 .fbmod that only replaces EBX assets."""
    magic, version, manifest, count = struct.unpack_from("<QIqi", raw, 0)
    if magic != MAGIC or version != VERSION:
        raise ValueError("Pacote .fbmod em formato desconhecido")
    p = 24
    profile = raw[p + 1:p + 1 + raw[p]].decode()
    p += 1 + raw[p]
    if profile != PROFILE:
        raise ValueError(f"Pacote feito para outro jogo: {profile}")
    head = struct.unpack_from("<I", raw, p)[0]
    p += 4
    for _ in range(6):  # title, author, category, version, description, link
        p = raw.index(b"\0", p) + 1
    total = struct.unpack_from("<i", raw, p)[0]
    p += 4
    resources = []
    for _ in range(total):
        kind, index = struct.unpack_from("<Bi", raw, p)
        p += 5
        end = raw.index(b"\0", p)
        name = raw[p:end].decode()
        p = end + 1
        if index >= 0:
            sha1 = raw[p:p + 20]
            size, _, handler = struct.unpack_from("<qBi", raw, p + 20)
            p = raw.index(b"\0", p + 33) + 1  # user data
        bundles = struct.unpack_from("<i", raw, p)[0]
        p += 4 + 4 * bundles
        if index < 0:
            continue
        if kind != TYPE_EBX or handler or bundles or not 0 <= index < count:
            raise ValueError(f"Recurso sem suporte no pacote: {name}")
        offset, length = struct.unpack_from("<qq", raw, manifest + 16 * index)
        start = manifest + 16 * count + offset
        data = raw[start:start + length]
        if hashlib.sha1(data).digest() != sha1 or len(decompress_frostbite(data)) != size:
            raise ValueError(f"Recurso corrompido no pacote: {name}")
        resources.append(Resource(name.lower(), sha1, size, data))
    if len({r.name for r in resources}) != len(resources) or not resources:
        raise ValueError("Pacote vazio ou com recursos repetidos")
    return head, resources


def holds(raw, mods):
    lowered = raw.lower()
    return any(mod.needle in lowered for mod in mods.values())


def swap(bundle, mods):
    """Point the bundle's entries for modified assets at the new data. Returns how many were swapped."""
    entries = bundle.get("ebx")
    swapped = growth = 0
    for i, entry in enumerate(entries.value if entries else ()):
        mod = mods.get(entry["name"].py().lower())
        if mod is None:
            continue
        growth += len(mod.data) - entry["size"].py()
        # casPatchType 1 is how the stock patch marks an asset it replaces outright.
        entries.value[i] = db.container(db.DICT, "", [
            entry["name"], db.sha1("sha1", mod.sha1), db.int64("size", len(mod.data)),
            db.int64("originalSize", mod.original_size), db.int32("casPatchType", 1)], anonymous=True)
        swapped += 1
    if swapped:
        total = bundle["totalSize"]
        total.value = struct.pack("<q", total.py() + growth)
    return swapped


def bundle_list(sb):
    """Bounds of the bundle list in a cas superbundle file, which must hold nothing else."""
    opening = bytes([db.LIST]) + b"bundles\0"
    if not sb or sb[0] != db.DICT | db.ANONYMOUS:
        raise ValueError("Superbundle em formato desconhecido")
    size, p = db.read_varint(sb, 1)
    if p + size != len(sb) or sb[p:p + len(opening)] != opening:
        raise ValueError("Superbundle em formato desconhecido")
    size, start = db.read_varint(sb, p + len(opening))
    if start + size != len(sb) - 1 or sb[-2:] != b"\0\0":
        raise ValueError("Superbundle em formato desconhecido")
    return start, start + size - 1


def bundle_end(sb, offset):
    """End of the bundle that starts at offset, from its header alone."""
    if sb[offset] != db.DICT | db.ANONYMOUS:
        raise ValueError("Bundle em formato desconhecido")
    size, p = db.read_varint(sb, offset + 1)
    return p + size


def rebuild(toc, patch_sb, base_sb, mods):
    """Lay the patch superbundle out again with modified bundles swapped in.

    Returns (sb bytes, swapped entries). The toc node is updated in place to index the new file.
    """
    first, last = bundle_list(patch_sb) if patch_sb else (0, 0)
    parts, placed, swapped, position = [], [], 0, 0
    for entry in toc["bundles"].value:
        offset, size = entry["offset"].py(), entry["size"].py()
        if entry.flag("base"):  # stays in the base game's superbundle
            if holds(base_sb[offset:offset + size], mods):
                raise ValueError(f"Bundle só existe no jogo base, ainda sem suporte: {entry['id'].py()}")
            continue
        if offset < first or offset + size > last or bundle_end(patch_sb, offset) != offset + size:
            raise ValueError(f"Índice de bundle divergente: {entry['id'].py()}")
        raw = patch_sb[offset:offset + size]
        if holds(raw, mods):
            bundle, end = db.load(raw)
            if end != size or not entry.flag("delta"):
                raise ValueError(f"Bundle em formato inesperado: {entry['id'].py()}")
            count = swap(bundle, mods)
            swapped += count
            if count:
                raw = bundle.dump()
        parts.append(raw)
        placed.append((entry, position, len(raw)))
        position += len(raw)
    body = b"".join(parts) + b"\0"
    listing = bytes([db.LIST]) + b"bundles\0" + db.varint(len(body))
    opening = bytes([db.DICT | db.ANONYMOUS]) + db.varint(len(listing) + len(body) + 1) + listing
    for entry, position, size in placed:
        entry["offset"].value = struct.pack("<q", len(opening) + position)
        entry["size"].value = struct.pack("<i", size)
    return opening + body + b"\0", swapped


def write_cas(stock, out, resources):
    """Append the resources to a new archive next to the stock ones. Returns the archive's file name."""
    index = max((int(p.stem[4:]) for p in stock.glob("cas_*.cas")), default=0) + 1
    catalog = bytearray((stock / "cas.cat").read_bytes())
    if catalog[:16] != CAT_MAGIC or (len(catalog) - 16) % 32:
        raise ValueError("Catálogo cas.cat em formato desconhecido")
    known = {bytes(catalog[p:p + 20]) for p in range(16, len(catalog), 32)}
    archive = bytearray()
    for resource in resources:
        if resource.sha1 in known:
            continue
        known.add(resource.sha1)
        archive += struct.pack(">I", CAS_ENTRY) + resource.sha1 + struct.pack("<q", len(resource.data))
        catalog += resource.sha1 + struct.pack("<IIi", len(archive), len(resource.data), index)
        archive += resource.data
    name = f"cas_{index:02d}.cas"
    (out / name).write_bytes(archive)
    (out / "cas.cat").write_bytes(catalog)
    return name


def superbundles(data):
    root = data / "Win32"
    return {p.relative_to(data).with_suffix("").as_posix() for p in root.rglob("*.toc")} if root.is_dir() else set()


def read_optional(path):
    return path.read_bytes() if path.is_file() else b""


def read_toc(path):
    """Returns (container header, DbObject) of a toc file."""
    raw = path.read_bytes()
    if raw[:4] != TOC_MAGIC:
        raise ValueError(f"Índice em formato sem suporte: {path.name}")
    node, end = db.load(raw, TOC_HEADER)
    if end != len(raw):
        raise ValueError(f"Índice com dados extras: {path.name}")
    return raw[:TOC_HEADER], node


def inline_holds(toc, sb_path, mods):
    """Whether a superbundle that stores its assets inline names a modified asset.

    Only bundle headers are read: these files hold gigabytes of asset data after them.
    """
    if not sb_path.is_file():
        return False
    with open(sb_path, "rb") as sb:
        for entry in toc["bundles"].value:
            if entry.flag("base"):
                continue
            offset, size = entry["offset"].py(), entry["size"].py()
            sb.seek(offset)
            raw = sb.read(size if entry.flag("delta") else 4)  # delta bundles have no plain header
            if not entry.flag("delta"):
                raw = sb.read(min(size, struct.unpack(">I", raw)[0]))
            if holds(raw, mods):
                return True
    return False


def patch_data(root, out, mods):
    """Write every patched superbundle into out.

    Returns ({superbundle: swapped entries}, [superbundles left stock]). The second list holds the
    story DLC levels: they store assets inline instead of in cas archives, which is not written yet.
    """
    base, patch = root / BASE, root / PATCH
    changed, stock = {}, []
    for name in sorted(superbundles(base) | superbundles(patch)):
        toc_path = patch / (name + ".toc")
        source = patch if toc_path.is_file() else base
        header, toc = read_toc(source / (name + ".toc"))
        if not toc.flag("cas"):
            if inline_holds(toc, source / (name + ".sb"), mods):
                stock.append(name)
            continue
        patch_sb = read_optional(patch / (name + ".sb"))
        base_sb = read_optional(base / (name + ".sb"))
        if not holds(patch_sb, mods) and not holds(base_sb, mods):
            continue
        if source is base:
            raise ValueError(f"Superbundle fora do patch do jogo, ainda sem suporte: {name}")
        sb_bytes, swapped = rebuild(toc, patch_sb, base_sb, mods)
        if swapped:
            target = out / PATCH / (name + ".toc")
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(header + toc.dump())  # the stock header carries the signature block
            target.with_suffix(".sb").write_bytes(sb_bytes)
            changed[name] = swapped
    for data in sorted(p / "Data" for p in (root / "Update").iterdir() if p.is_dir() and p.name != PATCH.parts[1]):
        for name in sorted(superbundles(data)):
            toc = read_toc(data / (name + ".toc"))[1]
            sb = data / (name + ".sb")
            if not toc.flag("cas"):
                if inline_holds(toc, sb, mods):
                    stock.append(name)
            elif holds(read_optional(sb), mods):
                raise ValueError(f"Asset modificado em DLC com cas, ainda sem suporte: {sb.relative_to(root)}")
    return changed, sorted(set(stock))


def link_stock(root, out):
    """Symlink everything the mod leaves untouched."""
    (out / BASE).symlink_to(root / BASE, target_is_directory=True)
    for source in sorted(p for p in (root / "Update").iterdir() if p.is_dir()):
        dest = out / "Update" / source.name
        dest.mkdir(parents=True, exist_ok=True)
        if (source / "package.mft").is_file():
            (dest / "package.mft").symlink_to(source / "package.mft")
        if source.name != PATCH.parts[1] and (source / "Data").is_dir():
            (dest / "Data").symlink_to(source / "Data", target_is_directory=True)
    for file in sorted((root / PATCH).rglob("*")):
        target = out / PATCH / file.relative_to(root / PATCH)
        if file.is_file() and not target.exists():
            target.parent.mkdir(parents=True, exist_ok=True)
            target.symlink_to(file)


def verify(out, resources):
    """Follow the generated toc files the way the game does and read every modified asset back.

    Returns {asset name: bundles that now carry it}.
    """
    game = Game(out)
    mods = {r.name: r for r in resources}
    expected = {r.name: decompress_frostbite(r.data) for r in resources}
    seen = Counter()
    for toc_path in sorted((out / PATCH / "Win32").rglob("*.toc")):
        if toc_path.is_symlink():
            continue
        toc = read_toc(toc_path)[1]
        sb = toc_path.with_suffix(".sb").read_bytes()
        first, last = bundle_list(sb)
        for entry in toc["bundles"].value:
            if entry.flag("base"):
                continue
            offset, size = entry["offset"].py(), entry["size"].py()
            if offset < first or offset + size > last or bundle_end(sb, offset) != offset + size:
                raise ValueError(f"Tamanho de bundle divergente: {entry['id'].py()}")
            if not holds(sb[offset:offset + size], mods):
                continue
            for item in db.load(sb, offset)[0]["ebx"].value:
                name = item["name"].py().lower()
                if name not in mods:
                    continue
                if item["sha1"].value != mods[name].sha1 or game.resolve_cas(mods[name].sha1) != expected[name]:
                    raise ValueError(f"Asset divergente após a instalação: {name}")
                seen[name] += 1
    missing = sorted(mods.keys() - seen.keys())
    if missing:
        raise ValueError("Assets sem bundle no jogo: " + ", ".join(missing))
    return dict(seen)


def remove(out):
    """Delete a tree this installer wrote. Returns whether there was one."""
    if not out.exists() and not out.is_symlink():
        return False
    if out.is_symlink() or not (out / MARKER).is_file():
        raise ValueError(f"{out} não foi criado por este instalador. Remova manualmente se for o caso.")
    shutil.rmtree(out)
    return True


def install(root, package, manifest, out):
    """Generate the data tree for one built pack. Returns the summary also stored in the marker file."""
    root, out = root.resolve(), out.absolute()
    head, resources = read_fbmod(package)
    if head != manifest["game"]["head"]:
        raise ValueError("Pacote e manifesto são de versões diferentes do jogo")
    staging = out.with_name(out.name + ".tmp")
    remove(staging)
    (staging / PATCH).mkdir(parents=True)
    summary = {"version": 1, "game": manifest["game"], "companions": manifest["companions"], "pack": manifest["sha256"]}
    (staging / MARKER).write_text(json.dumps(summary) + "\n")  # marks the tree as ours before anything else lands
    try:
        summary["superbundles"], summary["stock"] = patch_data(root, staging, {r.name: r for r in resources})
        summary["archive"] = write_cas(root / PATCH, staging / PATCH, resources)
        link_stock(root, staging)
        summary["assets"] = verify(staging, resources)
        (staging / MARKER).write_text(json.dumps(summary, indent=2) + "\n")
        remove(out)
        staging.rename(out)
    except BaseException:
        shutil.rmtree(staging, ignore_errors=True)
        raise
    return summary
