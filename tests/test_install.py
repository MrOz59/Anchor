"""The installer against a tiny synthetic game tree that uses the same file formats as the real one."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest

from anchor import dbobject as db
from anchor.install import BASE, MARKER, PATCH, TOC_MAGIC, install, read_fbmod, remove
from anchor.vendor.offlinekeep.compression import compress_frostbite
from anchor.vendor.offlinekeep.fbmod import build_fbmod
from anchor.vendor.offlinekeep.gamefs import Game

HEAD = 578052
ASSET = "da3/actors/party/hero"
OTHER = "da3/actors/party/sidekick"
MANIFEST = {"version": 1, "game": {"build": "1", "patch": 11, "head": HEAD}, "companions": ["cassandra"], "sha256": "00"}


def stored(data):
    comp = compress_frostbite(data)
    return hashlib.sha1(comp).digest(), comp


def ebx(name, data, patch_type=None):
    sha, comp = stored(data)
    fields = [db.string("name", name), db.sha1("sha1", sha), db.int64("size", len(comp)), db.int64("originalSize", len(data))]
    if patch_type:
        fields.append(db.int32("casPatchType", patch_type))
    if patch_type == 2:
        fields += [db.sha1("baseSha1", bytes(20)), db.sha1("deltaSha1", bytes(range(20)))]
    return db.container(db.DICT, "", fields, anonymous=True)


def bundle(path, entries):
    total = sum(e["size"].py() for e in entries)
    return db.container(db.DICT, "", [
        db.string("path", path), db.int32("magicSalt", 0x70795A66), db.container(db.LIST, "ebx", entries),
        db.container(db.LIST, "res", []), db.boolean("alignMembers", False), db.int64("totalSize", total),
        db.int64("dbxTotalSize", 0)], anonymous=True).dump()


def write_superbundle(data_dir, name, bundles, cas=True):
    """bundles: [(id, bundle bytes or None, flag)]. None keeps the entry pointing into the base file."""
    body = [raw for _, raw, _ in bundles if raw is not None]
    if cas:
        inner = b"".join(body) + b"\0"
        listing = bytes([db.LIST]) + b"bundles\0" + db.varint(len(inner))
        sb = bytes([db.DICT | db.ANONYMOUS]) + db.varint(len(listing) + len(inner) + 1) + listing + inner + b"\0"
    else:
        sb = b"".join(body)
    entries = []
    for ident, raw, flag in bundles:
        offset, size = (sb.index(raw), len(raw)) if raw is not None else (16, 99)
        fields = [db.string("id", ident), db.int64("offset", offset), db.int32("size", size)]
        if flag:
            fields.append(db.boolean(flag, True))
        entries.append(db.container(db.DICT, "", fields, anonymous=True))
    top = [db.container(db.LIST, "bundles", entries), db.container(db.LIST, "chunks", [])]
    if cas:
        top.append(db.boolean("cas", True))
    path = data_dir / (name + ".toc")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(TOC_MAGIC + b"sig" + bytes(549) + db.container(db.DICT, "", top, anonymous=True).dump())
    path.with_suffix(".sb").write_bytes(sb)


def write_cas(data_dir, payloads):
    archive, catalog = bytearray(), bytearray(b"NyanNyanNyanNyan")
    for data in payloads:
        sha, comp = stored(data)
        archive += struct.pack(">I", 0xFACE0FF0) + sha + struct.pack("<q", len(comp))
        catalog += sha + struct.pack("<IIi", len(archive), len(comp), 1)
        archive += comp
    data_dir.mkdir(parents=True, exist_ok=True)
    (data_dir / "cas_01.cas").write_bytes(archive)
    (data_dir / "cas.cat").write_bytes(catalog)


def inline_bundle(names):
    meta = b"\x9d\x79\x8e\xd5" + b"".join(n.encode() + b"\0" for n in names)
    return struct.pack(">I", len(meta)) + meta + b"asset payload that is never scanned " * 4


def snapshot(root):
    return {p.relative_to(root).as_posix(): hashlib.sha1(p.read_bytes()).hexdigest() for p in sorted(root.rglob("*")) if p.is_file()}


class InstallTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / "game"
        self.out = Path(tmp.name) / "ModData" / "Test"
        base, patch = self.root / BASE, self.root / PATCH
        self.keep = bundle("win32/keep", [ebx(OTHER, b"sidekick v2" * 30, 1)])
        self.swap = bundle("win32/swap", [ebx(OTHER, b"sidekick v2" * 30), ebx(ASSET, b"hero stock" * 50, 2)])
        write_cas(base, [b"sidekick v1" * 30])
        write_cas(patch, [b"sidekick v2" * 30])
        write_superbundle(base, "Win32/party", [("win32/keep", bundle("win32/keep", []), None),
                                                ("win32/swap", bundle("win32/swap", []), None),
                                                ("win32/old", bundle("win32/old", [ebx(OTHER, b"sidekick v1" * 30)]), None)])
        write_superbundle(patch, "Win32/party", [("win32/keep", self.keep, "delta"), ("win32/old", None, "base"),
                                                 ("win32/swap", self.swap, "delta")])
        write_superbundle(patch, "Win32/untouched", [("win32/other", bundle("win32/other", [ebx(OTHER, b"sidekick v2" * 30, 1)]), "delta")])
        (patch / "layout.toc").write_bytes(b"layout")
        (self.root / "Update/Patch/package.mft").write_text("Name patch\r\nVersion 11\r\n")
        dlc = self.root / "Update/Story/Data"
        write_superbundle(dlc, "Win32/dlc/level", [("win32/dlc/level", inline_bundle([OTHER, ASSET]), None)], cas=False)
        write_superbundle(dlc, "Win32/dlc/quiet", [("win32/dlc/quiet", inline_bundle([OTHER]), None)], cas=False)
        (self.root / "Update/Story/package.mft").write_text("Name Story\r\n")
        self.modded = b"hero with co-op orders " * 80
        self.package = build_fbmod([(ASSET, self.modded)], HEAD, "test")

    def install(self):
        return install(self.root, self.package, MANIFEST, self.out)

    def test_swaps_only_the_modified_asset(self):
        before = snapshot(self.root)
        summary = self.install()
        self.assertEqual(snapshot(self.root), before, "stock game files must not change")
        self.assertEqual(summary["superbundles"], {"Win32/party": 1})
        self.assertEqual(summary["assets"], {ASSET: 1})
        self.assertEqual(summary["stock"], ["Win32/dlc/level"])
        self.assertEqual(json.loads((self.out / MARKER).read_text()), summary)

        patch = self.out / PATCH
        toc = db.load((patch / "Win32/party.toc").read_bytes(), 0x22C)[0]
        sb = (patch / "Win32/party.sb").read_bytes()
        self.assertEqual(db.load(sb)[1], len(sb))
        self.assertEqual((patch / "Win32/party.toc").read_bytes()[:0x22C], (self.root / PATCH / "Win32/party.toc").read_bytes()[:0x22C])
        entries = {e["id"].py(): e for e in toc["bundles"].value}
        self.assertEqual([c.name for c in entries["win32/old"].value], ["id", "offset", "size", "base"])
        self.assertEqual((entries["win32/old"]["offset"].py(), entries["win32/old"]["size"].py()), (16, 99))
        keep = entries["win32/keep"]
        self.assertEqual(sb[keep["offset"].py():keep["offset"].py() + keep["size"].py()], self.keep)
        swap = entries["win32/swap"]
        self.assertTrue(swap.flag("delta"))
        bundle_node, end = db.load(sb, swap["offset"].py())
        self.assertEqual(end - swap["offset"].py(), swap["size"].py())
        stock = db.load(self.swap)[0]
        sidekick, hero = bundle_node["ebx"].value
        self.assertEqual(sidekick.dump(), stock["ebx"].value[0].dump())
        sha, comp = stored(self.modded)
        self.assertEqual([c.name for c in hero.value], ["name", "sha1", "size", "originalSize", "casPatchType"])
        self.assertEqual((hero["sha1"].value, hero["size"].py(), hero["originalSize"].py(), hero["casPatchType"].py()),
                         (sha, len(comp), len(self.modded), 1))
        growth = len(comp) - stock["ebx"].value[1]["size"].py()
        self.assertEqual(bundle_node["totalSize"].py(), stock["totalSize"].py() + growth)

    def test_new_archive_resolves_through_the_catalog(self):
        self.install()
        patch = self.out / PATCH
        sha, comp = stored(self.modded)
        catalog, stock = (patch / "cas.cat").read_bytes(), (self.root / PATCH / "cas.cat").read_bytes()
        self.assertEqual(catalog[:len(stock)], stock)
        self.assertEqual(catalog[len(stock):], sha + struct.pack("<IIi", 32, len(comp), 2))
        archive = (patch / "cas_02.cas").read_bytes()
        self.assertEqual(archive, struct.pack(">I", 0xFACE0FF0) + sha + struct.pack("<q", len(comp)) + comp)
        self.assertEqual(Game(self.out).resolve_cas(sha), self.modded)

    def test_everything_else_is_linked(self):
        self.install()
        patch = self.out / PATCH
        self.assertEqual((self.out / BASE).resolve(), (self.root / BASE).resolve())
        for linked in ("cas_01.cas", "layout.toc", "Win32/untouched.toc", "Win32/untouched.sb"):
            self.assertTrue((patch / linked).is_symlink(), linked)
            self.assertEqual((patch / linked).read_bytes(), (self.root / PATCH / linked).read_bytes())
        for written in ("cas.cat", "cas_02.cas", "Win32/party.toc", "Win32/party.sb"):
            self.assertFalse((patch / written).is_symlink(), written)
        self.assertTrue((self.out / "Update/Patch/package.mft").is_symlink())
        self.assertTrue((self.out / "Update/Story/package.mft").is_symlink())
        self.assertEqual((self.out / "Update/Story/Data").resolve(), (self.root / "Update/Story/Data").resolve())

    def test_reinstall_replaces_and_remove_only_touches_own_trees(self):
        self.install()
        (self.out / "stale").write_text("left over")
        self.install()
        self.assertFalse((self.out / "stale").exists())
        self.assertFalse(self.out.with_name("Test.tmp").exists())
        self.assertTrue(remove(self.out))
        self.assertFalse(remove(self.out))
        self.assertTrue((self.root / BASE / "cas.cat").is_file(), "removing the tree must not follow its links")
        foreign = self.out.parent / "Default"
        foreign.mkdir()
        (foreign / "mods.json").write_text("[]")
        with self.assertRaises(ValueError):
            remove(foreign)
        with self.assertRaises(ValueError):
            install(self.root, self.package, MANIFEST, foreign)
        self.assertTrue((foreign / "mods.json").is_file())

    def test_asset_left_in_the_base_game_is_refused(self):
        base = self.root / BASE
        write_superbundle(base, "Win32/party", [("win32/keep", bundle("win32/keep", []), None),
                                                ("win32/swap", bundle("win32/swap", []), None),
                                                ("win32/old", bundle("win32/old", [ebx(ASSET, b"hero stock" * 50)]), None)])
        raw = (base / "Win32/party.sb").read_bytes()
        old = bundle("win32/old", [ebx(ASSET, b"hero stock" * 50)])
        write_superbundle(self.root / PATCH, "Win32/party", [("win32/keep", self.keep, "delta"), ("win32/swap", self.swap, "delta")])
        toc_path = self.root / PATCH / "Win32/party.toc"
        header, toc = toc_path.read_bytes()[:0x22C], db.load(toc_path.read_bytes(), 0x22C)[0]
        toc["bundles"].value.append(db.container(db.DICT, "", [
            db.string("id", "win32/old"), db.int64("offset", raw.index(old)), db.int32("size", len(old)),
            db.boolean("base", True)], anonymous=True))
        toc_path.write_bytes(header + toc.dump())
        with self.assertRaisesRegex(ValueError, "jogo base"):
            self.install()
        self.assertFalse(self.out.exists())
        self.assertFalse(self.out.with_name("Test.tmp").exists())

    def test_rejects_a_package_for_another_build(self):
        with self.assertRaisesRegex(ValueError, "versões diferentes"):
            install(self.root, build_fbmod([(ASSET, self.modded)], HEAD + 1, "test"), MANIFEST, self.out)

    def test_reads_back_what_the_pack_writer_stores(self):
        head, resources = read_fbmod(build_fbmod([(ASSET.upper(), self.modded), (OTHER, b"x" * 70000)], HEAD, "t", description="d"))
        self.assertEqual(head, HEAD)
        self.assertEqual([(r.name, r.original_size) for r in resources], [(ASSET, len(self.modded)), (OTHER, 70000)])
        self.assertEqual(resources[0].sha1, stored(self.modded)[0])
        damaged = bytearray(self.package)
        damaged[-1] ^= 1
        with self.assertRaises(ValueError):
            read_fbmod(bytes(damaged))


if __name__ == "__main__":
    unittest.main()
