"""Development rig: run the game in its own gamescope session, capture frames and send input.

The game gets a private X server, so tests neither need nor steal the desktop's focus, and the
save folder is put back afterwards so test autosaves do not replace the player's own.
A second copy of the game, the guest, can run at the same time in its own Wine prefix (--guest).
Usage: python -m anchor.lab [--guest] run | resume | stop | status | shot [file] | key NAME... | click X Y | move X Y
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import secrets
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

from . import seal
from .install import PACK_NAME

HEROIC = Path.home() / ".config/heroic"
UMU = HEROIC / "tools/runtimes/umu/umu_run.py"
GAME_ID = "umu-1222690"  # Dragon Age Inquisition in the umu/protonfixes database
SAVES = Path("pfx/drive_c/users/steamuser/Documents/BioWare/Dragon Age Inquisition/Save")
SHOTS = Path("build/shots")
TEST_SAVES = Path("build/test-saves")
LOG = Path("build/lab.log")
MEMORY = Path("build/lab.sock")
GUEST_MEMORY = Path("build/lab-guest.sock")
GUEST_PREFIX = Path("build/guest-prefix")  # copy of the game's Wine prefix, made on first use
NATIVE = Path("build/native")  # built by `make -C native`: the loader (dinput8.dll) and mods/<Name>/<Name>.dll
LOADER = NATIVE / "dinput8.dll"


def heroic_setup(guest=False):
    """(executable, wine prefix, proton folder) Heroic uses for the sideloaded game.

    The guest runs the same installation in its own prefix.
    """
    for game in json.loads((HEROIC / "sideload_apps/library.json").read_text())["games"]:
        executable = Path(game.get("install", {}).get("executable") or "")
        if executable.name == "DragonAgeInquisition.exe":
            settings = json.loads((HEROIC / "GamesConfig" / (game["app_name"] + ".json")).read_text())[game["app_name"]]
            prefix = GUEST_PREFIX.absolute() if guest else Path(settings["winePrefix"])
            return executable, prefix, Path(settings["wineVersion"]["bin"]).parent
    raise ValueError("Jogo não encontrado na biblioteca do Heroic")


def make_guest_prefix():
    """Copy the game's prefix for the guest. The game must be closed, so that the copy is consistent."""
    if GUEST_PREFIX.is_dir():
        return
    source = heroic_setup()[1]
    if prefix_processes(source):
        raise ValueError("Feche o jogo antes de criar o prefixo do convidado (ele é copiado do prefixo do jogo).")
    GUEST_PREFIX.parent.mkdir(parents=True, exist_ok=True)
    partial = GUEST_PREFIX.with_name(GUEST_PREFIX.name + ".tmp")
    if partial.exists():
        shutil.rmtree(partial)
    subprocess.run(["cp", "-a", "--reflink=auto", str(source), str(partial)], check=True)
    partial.rename(GUEST_PREFIX)


def environment(pid):
    try:
        raw = Path(f"/proc/{pid}/environ").read_bytes()
    except OSError:
        return {}
    return dict(item.decode(errors="replace").split("=", 1) for item in raw.split(b"\0") if b"=" in item)


def prefix_processes(prefix):
    """Every live process that runs inside the game's wine prefix, launcher included."""
    wanted = {str(prefix), str(prefix / "pfx")}
    found = []
    for entry in Path("/proc").iterdir():
        if entry.name.isdigit() and int(entry.name) != os.getpid():
            # Wine itself is given the prefix with a trailing slash.
            if environment(entry.name).get("WINEPREFIX", "").rstrip("/") in wanted:
                found.append(int(entry.name))
    return sorted(found)


def game_pid(prefix):
    """PID of the game that runs in this prefix."""
    for pid in prefix_processes(prefix):
        try:
            if Path(f"/proc/{pid}/comm").read_text().strip().lower() == "dragonageinquis":
                return pid
            # Some builds rename their main thread (the EA app's shows "Job4[0+4]"): go by the command line.
            program = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")[0].decode(errors="replace")
            if program.replace("\\", "/").lower().endswith("/dragonageinquisition.exe"):
                return pid
        except OSError:
            pass
    raise ValueError("O jogo não está aberto")


def stop(grace=8.0, guest=False):
    """Ask the game to quit, then kill whatever is left. It usually hangs on the way out."""
    prefix = heroic_setup(guest)[1]
    pids = prefix_processes(prefix)
    for sig, wait in ((signal.SIGTERM, grace), (signal.SIGKILL, 5.0)):
        for pid in prefix_processes(prefix):
            try:
                os.kill(pid, sig)
            except ProcessLookupError:
                pass
        deadline = time.monotonic() + wait
        while prefix_processes(prefix) and time.monotonic() < deadline:
            time.sleep(0.25)
    left = prefix_processes(prefix)
    if left:
        raise OSError(f"Processos do jogo ainda vivos: {left}")
    return len(pids)


def leftover_snapshots(guest=False):
    """Copies of the save folder left by sessions that ended without putting the saves back, oldest first."""
    role = "guest" if guest else "host"
    return sorted(LOG.parent.glob(f"saves-{role}-*"), key=lambda d: d.stat().st_mtime)


def restore_saves(saves, snapshot):
    """Undo what a test session did to the save folder: its autosaves replace the player's own."""
    for file in saves.iterdir():
        if file.is_file() and not (snapshot / file.name).is_file():
            file.unlink()
    for file in snapshot.iterdir():
        if not (saves / file.name).is_file() or (saves / file.name).read_bytes() != file.read_bytes():
            shutil.copy2(file, saves / file.name)
    shutil.rmtree(snapshot)


def answer_memory(client, prefix):
    """Serve one client of the memory socket: JSON request lines, each answered by a JSON line plus raw bytes."""
    mem = None
    try:
        with client, client.makefile("rwb") as stream:
            for line in stream:
                request = json.loads(line)
                try:
                    if mem is None:
                        pid = game_pid(prefix)
                        mem = os.open(f"/proc/{pid}/mem", os.O_RDWR)
                    if request["op"] == "maps":
                        data = Path(f"/proc/{pid}/maps").read_bytes()
                    elif request["op"] == "read":
                        data = os.pread(mem, request["size"], request["address"])
                    elif request["op"] == "write":
                        data = b""
                        os.pwrite(mem, bytes.fromhex(request["data"]), request["address"])
                    else:
                        raise ValueError("operação desconhecida")
                    head = {"ok": True, "size": len(data), "pid": pid}
                except (OSError, ValueError, KeyError, OverflowError) as exc:
                    data, head = b"", {"ok": False, "error": str(exc)}
                    if mem is not None:
                        os.close(mem)
                        mem = None
                stream.write(json.dumps(head).encode() + b"\n" + data)
                stream.flush()
    except (OSError, ValueError):
        pass
    finally:
        if mem is not None:
            os.close(mem)


def serve_memory(path, prefix):
    """Let other processes read and write the memory of the game in `prefix` through a socket. Returns the listener.

    The kernel (Yama ptrace_scope=1) only lets an ancestor of the game open its memory, and the
    process that runs the game is one, so it answers for everyone else. See anchor.memory.
    """
    path.parent.mkdir(parents=True, exist_ok=True)
    path.unlink(missing_ok=True)
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(str(path))
    path.chmod(0o600)
    listener.listen()

    def accept():
        while True:
            try:
                client = listener.accept()[0]
            except OSError:
                return
            threading.Thread(target=answer_memory, args=(client, prefix), daemon=True).start()

    threading.Thread(target=accept, daemon=True).start()
    return listener


def install_file(source, target):
    """Copy a built file into the game folder, if it differs."""
    if target.is_file() and target.read_bytes() == source.read_bytes():
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    # Replace the file instead of writing into it: another copy of the game may have it mapped.
    fresh = target.with_name(f"{target.name}.{os.getpid()}.new")  # two copies of the rig may start at once
    shutil.copy2(source, fresh)
    os.replace(fresh, target)


def install_mods(game_folder):
    """Put the loader and every built mod into the game folder (dinput8.dll, mods/<Name>/)."""
    if not LOADER.is_file():
        raise ValueError(f"{LOADER} não existe. Rode: make -C native")
    install_file(LOADER, game_folder / LOADER.name)
    for built in sorted((NATIVE / "mods").glob("*/*.dll")):
        install_file(built, game_folder / built.relative_to(NATIVE))


def coop_environment(mode, trace=0):
    """Put the loader and the mods next to the game and return the environment that makes Wine load
    them, with Anchor in `mode`."""
    install_mods(heroic_setup()[0].parent)
    env = {"WINEDLLOVERRIDES": "dinput8=n,b", "ANCHOR": mode, "ANCHOR_KEY": session_key()}
    if trace:
        env["ANCHOR_TRACE"] = str(trace)
    return env


LAB_KEY = Path("build/lab-key")


def session_key():
    """The passphrase the rig's games share (ANCHOR_KEY): the environment's, or one drawn once into build/lab-key."""
    if os.environ.get("ANCHOR_KEY"):
        return os.environ["ANCHOR_KEY"]
    if not LAB_KEY.is_file():
        LAB_KEY.parent.mkdir(parents=True, exist_ok=True)
        LAB_KEY.write_text(secrets.token_urlsafe(24) + "\n")
        LAB_KEY.chmod(0o600)
    return LAB_KEY.read_text().strip()


# What a client sends first: a connection request. The protocol version sits in the 12 bits at
# hex digits 12 to 15: 70 for build 922724 (the reference build), 71 for the EA app's 923305.
# A server of another version answers 80 00 00 30 00 00 00 00 10 instead of a challenge.
PROTOCOL_VERSIONS = (70, 71)


def connect_request(version):
    return bytes.fromhex(f"800000d00000{version:03x}000000052")


def probe(address, port=25200, timeout=2.0):
    """Ask a campaign server for a connection over UDP, sealed with the rig's key as the DLL does,
    in each protocol version the rig knows.

    Returns its answer opened (a 12-byte challenge, or the refusal of the last version tried), or None.
    """
    master = seal.master_key(session_key())
    answer = None
    for version in PROTOCOL_VERSIONS:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            udp.settimeout(timeout)
            udp.sendto(seal.seal(master, secrets.randbits(64) | 1, 1, connect_request(version)), (address, port))
            try:
                opened = seal.open_sealed(master, udp.recvfrom(4096)[0])
            except (socket.timeout, ConnectionError):
                continue
            answer = opened[2] if opened else None
            if answer and len(answer) == 12:
                return answer
    return answer


def run(game_args, size=(1280, 720), visible=False, keep_saves=False, test_saves=None, env_extra=None, guest=False):
    """Start the game inside gamescope and wait for it to exit. Returns the exit code.

    The save folder is put back as it was afterwards, unless keep_saves is set. Files in test_saves
    are copied into it for the session. Continue opens the slot that the profile recorded last, so a
    test set is a save together with the ProfileOptions files written in the same session.
    """
    if guest:
        make_guest_prefix()
    executable, prefix, proton = heroic_setup(guest)
    if prefix_processes(prefix):
        raise ValueError("O jogo já está aberto. Rode stop antes.")
    left = leftover_snapshots(guest)
    if left:
        # The save folder may still hold a test session's saves: a new copy of it would make them permanent.
        raise ValueError(f"Uma sessão anterior terminou sem devolver os saves. A cópia de antes dela está em {left[-1]}. "
                         f"Confira e rode: python -m anchor.lab {'--guest ' if guest else ''}restore-saves")
    saves = prefix / SAVES
    snapshot = None
    if not keep_saves and saves.is_dir():
        LOG.parent.mkdir(parents=True, exist_ok=True)
        snapshot = Path(tempfile.mkdtemp(prefix=f"saves-{'guest' if guest else 'host'}-", dir=LOG.parent))
        for file in saves.iterdir():
            if file.is_file():
                shutil.copy2(file, snapshot / file.name)
        for file in sorted(test_saves.iterdir()) if test_saves and test_saves.is_dir() else ():
            shutil.copy2(file, saves / file.name)
    env = {k: v for k, v in os.environ.items() if k not in ("LD_PRELOAD", "WINEDEBUG")}
    env.update(GAMEID=GAME_ID, WINEPREFIX=str(prefix), PROTONPATH=str(proton), PROTON_VERB="waitforexitandrun",
               WINE_FULLSCREEN_FSR="0", DXVK_LOG_LEVEL="warn")
    if "LAB_WINEDEBUG" in os.environ:  # e.g. +xinput,+hid to see what Wine makes of an input device
        env["WINEDEBUG"] = os.environ["LAB_WINEDEBUG"]
    env.update(env_extra or {})
    command = ["gamescope", "--backend", "wayland" if visible else "headless",
               "-W", str(size[0]), "-H", str(size[1]), "-w", str(size[0]), "-h", str(size[1]), "-r", "60",
               "--", "python3", str(UMU), str(executable), *game_args]
    LOG.parent.mkdir(parents=True, exist_ok=True)
    socket_path = GUEST_MEMORY if guest else MEMORY
    memory = serve_memory(socket_path, prefix)

    def quit_on_signal(signum, frame):
        raise SystemExit(128 + signum)

    # Stopping this process (a terminal closing, a task being stopped) must still put the saves back.
    previous = {sig: signal.signal(sig, quit_on_signal) for sig in (signal.SIGTERM, signal.SIGHUP)}
    try:
        with LOG.open("ab") as log:
            log.write(f"\n=== {time.strftime('%F %T')} {'guest ' if guest else ''}{' '.join(game_args)}\n".encode())
            log.flush()
            return subprocess.call(command, cwd=executable.parent, env=env, stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True)
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)
        memory.close()
        socket_path.unlink(missing_ok=True)
        if snapshot:
            if prefix_processes(prefix):
                stop(guest=guest)  # the game would keep writing saves after they are put back
            restore_saves(saves, snapshot)


def session(guest=False):
    """(game PID, X display, gamescope wayland socket) of the game started by run."""
    prefix = heroic_setup(guest)[1]
    pid = game_pid(prefix)
    # Inside the Proton container the socket is remapped, so take its name from the launcher outside.
    for launcher in prefix_processes(prefix):
        env = environment(launcher)
        if env.get("GAMESCOPE_WAYLAND_DISPLAY", "/").startswith("/"):
            continue
        return pid, env["DISPLAY"], env["GAMESCOPE_WAYLAND_DISPLAY"]
    raise ValueError("O jogo aberto não foi iniciado por lab run")


def shot(path=None, guest=False):
    """Save the current frame as PNG. Returns the file."""
    _, _, socket = session(guest)
    if path is None:
        SHOTS.mkdir(parents=True, exist_ok=True)
        path = SHOTS / f"{'guest-' if guest else ''}{time.strftime('%H%M%S')}.png"
    path = Path(path).absolute()
    path.unlink(missing_ok=True)
    subprocess.run(["gamescopectl", "screenshot", str(path)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                   env=dict(os.environ, GAMESCOPE_WAYLAND_DISPLAY=socket))
    deadline, size = time.monotonic() + 10, -1
    while time.monotonic() < deadline:
        time.sleep(0.2)
        if path.is_file() and path.stat().st_size == size and size > 0:
            return path
        size = path.stat().st_size if path.is_file() else -1
    raise OSError("O gamescope não gravou a captura")


def brightness(path):
    from PIL import Image, ImageStat
    return ImageStat.Stat(Image.open(path).convert("L")).mean[0]


def resume(timeout=180.0, guest=False):
    """From a fresh start, click through the title screen and the Continue entry. Returns the last frame."""
    frame = SHOTS / ("guest-resume.png" if guest else "resume.png")
    deadline = time.monotonic() + timeout
    while True:  # the title screen is the first bright frame after the dark notices
        try:
            if brightness(shot(frame, guest)) > 60:
                break
        except (ValueError, OSError, IndexError, subprocess.CalledProcessError):
            pass
        if time.monotonic() > deadline:
            raise OSError("O jogo não chegou à tela de título")
        time.sleep(3)
    pad = Input(guest)
    try:
        time.sleep(2)
        pad.click(640, 550)  # "click to continue"
        time.sleep(7)
        pad.click(87, 243)  # Continue
    finally:
        pad.close()
    time.sleep(12)
    previous = None
    while time.monotonic() < deadline + 120:  # loading ends when two frames in a row are bright and differ
        time.sleep(4)
        level = brightness(shot(frame, guest))
        if previous is not None and level > 40 and previous > 40:
            return frame
        previous = level
    raise OSError("O save não terminou de carregar")


class Input:
    """Keyboard and pointer events injected into the game's private X server."""

    def __init__(self, guest=False):
        from Xlib import X, XK, display
        from Xlib.ext import xtest
        self.x, self.xk, self.xtest = X, XK, xtest
        self.display = display.Display(session(guest)[1])

    def code(self, name):
        code = self.display.keysym_to_keycode(self.xk.string_to_keysym(name))
        if not code:
            raise ValueError(f"Tecla desconhecida: {name}")
        return code

    def key(self, name, hold=0.09):
        """A key, with modifiers held when written as `shift+a` or `ctrl+shift+Tab`."""
        *modifiers, last = name.split("+") if len(name) > 1 else [name]
        names = {"shift": "Shift_L", "ctrl": "Control_L", "alt": "Alt_L"}
        held = [self.code(names.get(m.lower(), m)) for m in modifiers]
        code = self.code(last)
        for c in held:
            self.xtest.fake_input(self.display, self.x.KeyPress, c)
        self.xtest.fake_input(self.display, self.x.KeyPress, code)
        self.display.sync()
        time.sleep(hold)
        self.xtest.fake_input(self.display, self.x.KeyRelease, code)
        for c in reversed(held):
            self.xtest.fake_input(self.display, self.x.KeyRelease, c)
        self.display.sync()

    def move(self, x, y):
        self.xtest.fake_input(self.display, self.x.MotionNotify, x=x, y=y)
        self.display.sync()

    def click(self, x, y, button=1):
        self.move(x, y)
        time.sleep(0.15)
        self.xtest.fake_input(self.display, self.x.ButtonPress, button)
        self.display.sync()
        time.sleep(0.09)
        self.xtest.fake_input(self.display, self.x.ButtonRelease, button)
        self.display.sync()

    def close(self):
        self.display.close()


def main():
    parser = argparse.ArgumentParser(description="Test rig: the game in a gamescope session of its own")
    parser.add_argument("--guest", action="store_true", help="act on the second copy of the game (the guest)")
    sub = parser.add_subparsers(dest="command", required=True)
    r = sub.add_parser("run", help="open the game and wait for it to close")
    r.add_argument("--stock", action="store_true", help="without the mod (original data)")
    r.add_argument("--visible", action="store_true", help="show the window instead of running headless")
    r.add_argument("--size", default="1280x720")
    r.add_argument("--keep-saves", action="store_true", help="keep the saves made during the test")
    r.add_argument("--test-saves", type=Path, default=TEST_SAVES,
                   help="saves copied into the game only during the test (default: build/test-saves)")
    r.add_argument("--coop", metavar="MODE", help="load the co-op DLL in this mode (e.g. host)")
    r.add_argument("--trace", type=int, default=0, help="with --coop: log the first N packets")
    r.add_argument("extra", nargs="*", help="extra game arguments")
    sub.add_parser("resume", help="after run: pass the title screen and load the last save")
    pr = sub.add_parser("probe", help="ask the campaign server (opened with --coop host) for a connection over UDP")
    pr.add_argument("address", nargs="?", default="127.0.0.1")
    pr.add_argument("--port", type=int, default=25200)
    sub.add_parser("stop", help="close the game, killing it if it hangs")
    rs = sub.add_parser("restore-saves", help="put back the saves of an interrupted session (the game must be closed)")
    rs.add_argument("--from", dest="source", type=Path, help="copy to use (default: the only one left)")
    sub.add_parser("status", help="tell whether the game is open and where")
    s = sub.add_parser("shot", help="capture the game's screen")
    s.add_argument("file", nargs="?")
    k = sub.add_parser("key", help="press keys in sequence, by X11 keysym name")
    k.add_argument("names", nargs="+")
    k.add_argument("--hold", type=float, default=0.09)
    k.add_argument("--gap", type=float, default=0.25)
    for name in ("click", "move"):
        c = sub.add_parser(name)
        c.add_argument("x", type=int)
        c.add_argument("y", type=int)
        if name == "click":
            c.add_argument("--button", type=int, default=1)
    args = parser.parse_args()
    if args.command == "run":
        game_args = ([] if args.stock else ["-dataPath", "ModData/" + PACK_NAME]) + args.extra
        width, height = args.size.split("x")
        env_extra = coop_environment(args.coop, args.trace) if args.coop else None
        sys.exit(run(game_args, (int(width), int(height)), args.visible, args.keep_saves, args.test_saves, env_extra,
                     args.guest))
    if args.command == "probe":
        answer = probe(args.address, args.port)
        if answer is None:
            sys.exit(f"Sem resposta de {args.address}:{args.port}")
        print(f"{args.address}:{args.port} respondeu: {answer.hex(' ')}")
        return
    if args.command == "stop":
        print(f"{stop(guest=args.guest)} processos encerrados")
    elif args.command == "restore-saves":
        prefix = heroic_setup(args.guest)[1]
        if prefix_processes(prefix):
            raise ValueError("O jogo está aberto. Rode stop antes.")
        left = leftover_snapshots(args.guest)
        source = args.source or (left[0] if len(left) == 1 else None)
        if source is None:
            raise ValueError("Nenhuma cópia sobrou." if not left else
                             "Há mais de uma cópia: escolha com --from. " + ", ".join(str(d) for d in left))
        restore_saves(prefix / SAVES, source)
        print(f"Saves devolvidos a partir de {source}")
    elif args.command == "status":
        pid, x_display, socket = session(args.guest)
        arguments = Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace").strip()
        print(f"PID {pid} | X {x_display} | gamescope {socket} | {arguments}")
    elif args.command == "shot":
        print(shot(args.file, args.guest))
    elif args.command == "resume":
        print(resume(guest=args.guest))
    else:
        device = Input(args.guest)
        try:
            if args.command == "key":
                for name in args.names:
                    device.key(name, args.hold)
                    time.sleep(args.gap)
            elif args.command == "click":
                device.click(args.x, args.y, args.button)
            else:
                device.move(args.x, args.y)
        finally:
            device.close()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
    except (OSError, ValueError, ImportError, subprocess.CalledProcessError) as exc:
        sys.exit(str(exc) or type(exc).__name__)
