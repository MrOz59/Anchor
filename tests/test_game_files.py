"""Checks against a real Dragon Age Inquisition install. Set DAI_GAME to its folder to run them."""
import os
from pathlib import Path
import tempfile
import unittest

from anchor.build import DEFAULT_PARTY, MOD_NAME, SPARE, build, enum
from anchor.game import CONFIG, FOLLOWER, load_assets
from anchor.install import PATCH, install, read_fbmod, read_optional, read_toc, rebuild, superbundles
from anchor.vendor.offlinekeep.compression import decompress_frostbite

GAME = os.environ.get("DAI_GAME")


@unittest.skipUnless(GAME and Path(GAME, "DragonAgeInquisition.exe").is_file(), "DAI_GAME não aponta para o jogo")
class GameFilesTest(unittest.TestCase):
    def test_unmodified_rebuild_reproduces_every_stock_patch_superbundle(self):
        patch = Path(GAME) / PATCH
        checked = 0
        for name in sorted(superbundles(patch)):
            header, toc = read_toc(patch / (name + ".toc"))
            if not toc.flag("cas"):
                continue
            stock = read_optional(patch / (name + ".sb"))
            sb, swapped = rebuild(toc, stock, b"", {})
            self.assertEqual((sb, swapped), (stock, 0), name)
            self.assertEqual(header + toc.dump(), (patch / (name + ".toc")).read_bytes(), name)
            checked += 1
        self.assertGreater(checked, 100)

    def test_built_pack_installs_and_reads_back(self):
        with tempfile.TemporaryDirectory(dir=Path(GAME).parent) as tmp:  # same disk as the game, not /tmp
            pack = build(Path(GAME), list(DEFAULT_PARTY), Path(tmp) / "pack")
            package = (Path(tmp) / "pack" / MOD_NAME).read_bytes()
            summary = install(Path(GAME), package, pack, Path(tmp) / "ModData")
            self.assertEqual(sum(summary["assets"].values()), sum(summary["superbundles"].values()))
            assets = load_assets(Path(tmp) / "ModData", pack["companions"])  # the vendored reader, not ours
            resources = read_fbmod(package)[1]
            for resource in resources:
                self.assertEqual(assets[resource.name].d, decompress_frostbite(resource.data), resource.name)
            # The input action table is full, so the pack may only rebind actions that already exist.
            concepts = CONFIG + "playerinputconcepts"
            self.assertEqual({r.name for r in resources}, {concepts} | {FOLLOWER + name for name in DEFAULT_PARTY})
            edited = assets[concepts]
            stock = load_assets(Path(GAME), pack["companions"])[concepts]
            self.assertEqual(len(edited.matching("InputActionsData")), len(stock.matching("InputActionsData")))
            for channel, name in enumerate(SPARE, 1):
                binding = edited.one("InputActionsData", ConceptIdentifier=enum(edited, "InputConceptIdentifiers", name))
                keys = [edited.objects[ref["ref"]] for ref in binding["InputActions"]]
                self.assertEqual([(k["$type"], k["Key"]) for k in keys],
                                 [("KeyboardInputActionData", enum(edited, "InputDeviceKeys", f"IDK_Numpad{channel}"))])


if __name__ == "__main__":
    unittest.main()
