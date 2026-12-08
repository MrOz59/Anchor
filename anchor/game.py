"""Resolve the running Proton copy and read the assets used by the campaign pilot."""
from dataclasses import dataclass
import json
from pathlib import Path
import re

from .ebx_edit import Asset
from .vendor.offlinekeep.gamefs import DbReader, Game, read_container


@dataclass(frozen=True)
class RunningGame:
    pid: int
    root: Path
    prefix: Path | None
    proton: str

    @property
    def display(self):
        """X display the game draws on: the desktop's, or gamescope's own when it runs inside one."""
        try:
            env = Path(f"/proc/{self.pid}/environ").read_bytes().split(b"\0")
        except OSError:
            return None
        return next((item[8:].decode() for item in env if item.startswith(b"DISPLAY=")), None)

    @property
    def arguments(self):
        try:
            return Path(f"/proc/{self.pid}/cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace")
        except OSError:
            return ""

    @property
    def save_dir(self):
        if self.prefix:
            return self.prefix / "drive_c/users/steamuser/Documents/BioWare/Dragon Age Inquisition/Save"

    def keyboard_mode(self):
        if self.save_dir:
            profile = self.save_dir / "ProfileOptions_profile"
            if profile.is_file():
                for line in profile.read_text(errors="replace").splitlines():
                    if line.split() == ["GstInput.GamePad", "1"]:
                        return False
                    if line.split() == ["GstInput.GamePad", "0"]:
                        return True
        return None


def running_game():
    games = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            if entry.joinpath("comm").read_text().strip().lower() != "dragonageinquis":
                continue
            env = dict(item.split(b"=", 1) for item in (entry / "environ").read_bytes().split(b"\0") if b"=" in item)
            root = Path(env.get(b"STEAM_COMPAT_INSTALL_PATH", b"").decode())
            if not (root / "DragonAgeInquisition.exe").is_file():
                root = (entry / "cwd").resolve(strict=True)
            if not (root / "DragonAgeInquisition.exe").is_file():
                continue
            prefix = env.get(b"WINEPREFIX")
            tool = env.get(b"STEAM_COMPAT_TOOL_PATHS", b"").decode().split(":")[0]
            games.append(RunningGame(int(entry.name), root, Path(prefix.decode()) if prefix else None, Path(tool).name))
        except (OSError, ValueError):
            continue
    if len(games) != 1:
        raise ValueError(f"Esperava um Inquisition aberto, encontrei {len(games)}.")
    return games[0]


def game_info(root):
    patch = (root / "Update/Patch/package.mft").read_text()
    version = re.search(r"^Version\s+(\d+)\s*$", patch, re.MULTILINE)
    head = DbReader(read_container(root / "Update/Patch/Data/layout.toc")).read()[1]["head"]
    return {"build": str(json.loads((root / "version.json").read_text())["build"]),
            "patch": int(version[1]) if version else None, "head": head}


CONFIG = "da3/configurations/input/"
FOLLOWER = "da3/actors/party/specializations/follower/gen_partymember_"
SP_LEVEL = "da3/logic/levels/globalsplevelstart"
OBJECTIVES = "da3/actors/party/partymember_logic_objectives"
TACTICS = "da3/configurations/da3tacticalbrainsettings"
SPAWNER = "da3/designcontent/prefabs/multiplayer/global/events/mp_npcspawner"
GROUPS = {"cassandra": "00", "solas": "00", "varric": "00", "blackwall": "03", "cole": "03",
          "dorian": "03", "ironbull": "03", "sera": "03", "vivienne": "03"}


def load_assets(root, members):
    game = Game(root)
    requested = {"globals": {SP_LEVEL, OBJECTIVES, TACTICS, CONFIG + "playerinputconcepts", CONFIG + "playerinputmapping"},
                 "multiplayer": {SPAWNER}}
    for member in members:
        requested.setdefault("partymembers_sp_" + GROUPS[member], set()).add(FOLLOWER + member)
    result = {}
    for sb, wanted in requested.items():
        for source in (game.patch.root, game.base.root):
            if not wanted:
                break
            path = source / "Win32" / (sb + ".sb")
            if not path.is_file():
                continue
            bundles = DbReader(read_container(path)).read()[1]["bundles"]
            for bundle in bundles:
                for entry in bundle.get("ebx", []):
                    name = entry["name"].lower()
                    if name in wanted:
                        data = game.read_entry(entry)
                        if len(data) != entry["originalsize"]:
                            raise ValueError(f"EBX incompleto: {name}")
                        result[name] = Asset(data)
                        wanted.remove(name)
        if wanted:
            raise ValueError("EBX ausente: " + ", ".join(sorted(wanted)))
    return result
