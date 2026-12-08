import argparse
import asyncio
import getpass
import hashlib
import json
import os
import sys
from contextlib import suppress
from pathlib import Path

from .build import DEFAULT_PARTY, MANIFEST, MOD_NAME, build, validate_party
from .game import game_info, running_game
from .input import GameInput, Preview
from .install import MARKER, PACK_NAME, install, remove
from .roster import latest_save
from .session import Session, close_writer, connect, read_line, send_line

BUILD = Path("build")


def doctor():
    game = running_game()
    info = game_info(game.root)
    print(f"Inquisition PID {game.pid} | build {info['build']} | patch {info['patch']} | Frostbite head {info['head']}")
    print(f"Jogo     {game.root}\nProton   {game.proton}\nPrefixo  {game.prefix}")
    if game.save_dir and game.save_dir.is_dir():
        try:
            save = latest_save(game.save_dir)
            print(f"Checkpoint   {save.file}\nMapa         {save.level}\nGrupo salvo  {', '.join(save.members)}")
        except ValueError as exc:
            print(f"Checkpoint   {exc}")
    mode = {True: "teclado/mouse", False: "controle", None: "desconhecido"}
    print(f"Entrada configurada  {mode[game.keyboard_mode()]}")
    marker = game.root / "ModData" / PACK_NAME / MARKER
    if marker.is_file():
        current = (BUILD / MANIFEST).is_file() and json.loads(marker.read_text())["pack"] == json.loads((BUILD / MANIFEST).read_text())["sha256"]
        print(f"Mod instalado  sim ({'mesmo pacote de build/' if current else 'pacote diferente do que está em build/'})")
    else:
        print("Mod instalado  não (rode install)")
    loaded = "-datapath" in game.arguments.lower()
    print(f"Jogo usando o mod  {'sim' if loaded else 'não, falta o argumento -dataPath ModData/' + PACK_NAME}")
    output = GameInput(game)
    try:
        print(f"Janela do jogo em foco  {'sim' if output.ready() else 'não'}")
    finally:
        output.close()


def read_pack(directory):
    pack = json.loads((directory / MANIFEST).read_text())
    validate_party(pack["companions"])
    digest = hashlib.sha256((directory / MOD_NAME).read_bytes()).hexdigest()
    if pack["version"] != 1 or digest != pack["sha256"]:
        raise ValueError("Manifesto e pacote Frosty não correspondem. Gere-os juntos com build.")
    return pack


def game_root(path):
    """The given install, or the one that is running."""
    return (path or running_game().root).resolve()


def install_pack(args):
    root = game_root(args.game)
    out = args.out or root / "ModData" / PACK_NAME
    with suppress(ValueError):  # no game open is the normal case here
        if "-datapath" in running_game().arguments.lower():
            raise OSError("Feche o jogo antes de alterar a pasta de dados que ele está usando.")
    if args.remove:
        print(f"Removido: {out}" if remove(out) else f"Nada instalado em {out}")
        return
    pack = read_pack(args.pack)
    if game_info(root) != pack["game"]:
        raise ValueError("A instalação do jogo difere da usada para gerar o pacote. Rode build de novo.")
    print("Lendo os superbundles do jogo...", flush=True)
    summary = install(root, (args.pack / MOD_NAME).read_bytes(), pack, out)
    bundles = sum(summary["superbundles"].values())
    print(f"{out}\n{len(summary['superbundles'])} superbundles, {bundles} bundles, arquivo {summary['archive']}")
    if summary["stock"]:
        print(f"Sem alteração: {len(summary['stock'])} níveis de DLC de história (formato sem cas). "
              "As ordens podem não responder nessas áreas.")
    relative = out.relative_to(root).as_posix() if out.is_relative_to(root) else None
    print("Argumento de inicialização do jogo:  -dataPath " + (relative or f'"{out}" (caminho visto pelo Wine)'))


async def host(args):
    pack = read_pack(args.pack)
    if args.dry_run:
        output = Preview()
    else:
        game = running_game()
        if game_info(game.root) != pack["game"]:
            raise ValueError("A versão aberta difere da usada para gerar o pacote")
        output = GameInput(game, args.wait_focus)
        if game.keyboard_mode() is False:
            print("O perfil está em modo controle. Os comandos do protótipo usam o mapa de teclado do jogo.")
    session = Session(pack["companions"], output)
    try:
        server = await session.serve(args.bind, args.port)
        async with server:
            address, port, *_ = server.sockets[0].getsockname()
            print(f"{'Simulação' if args.dry_run else 'Entrada no jogo'} em {address} porta {port}")
            for member in pack["companions"]:
                print(f"{member}  {session.invite(member)}")
            print("Ctrl+C encerra a sessão.", flush=True)
            await server.serve_forever()
    finally:
        await session.shutdown()
        if isinstance(output, GameInput):
            output.close()


def read_invite():
    if sys.stdin.isatty():
        return getpass.getpass("Convite do companheiro: ")
    line = bytearray()  # piped input: take one line and leave the orders after it unread
    while (byte := os.read(sys.stdin.fileno(), 1)) not in (b"", b"\n"):
        line += byte
    return line.decode()


async def join(args):
    invite = read_invite()
    reader, writer, member = await connect(args.host, args.port, invite)
    print(f"Companheiro: {member}. Digite hold, release ou sair.")
    keyboard = asyncio.StreamReader()
    transport = None
    waiter = None
    try:
        transport, _ = await asyncio.get_running_loop().connect_read_pipe(lambda: asyncio.StreamReaderProtocol(keyboard), sys.stdin)
        waiter = asyncio.create_task(keyboard.readline())
        while True:
            done, _ = await asyncio.wait([waiter], timeout=30)
            if not done:
                await send_line(writer, "ping")
                if await read_line(reader, 8) != "pong":
                    raise ValueError("Resposta inesperada do anfitrião")
                continue
            action = waiter.result().decode().strip().lower()
            if action in ("", "sair", "quit"):
                await send_line(writer, "quit")
                break
            if action in ("hold", "release"):
                await send_line(writer, action)
                print(await read_line(reader, 8), flush=True)
            else:
                print("Ordens disponíveis: hold, release, sair.")
            waiter = asyncio.create_task(keyboard.readline())
    finally:
        if waiter:
            waiter.cancel()
            with suppress(asyncio.CancelledError):
                await waiter
        if transport:
            transport.close()
        await close_writer(writer)


def main():
    parser = argparse.ArgumentParser(description="Anchor • Dragon Age: Inquisition campaign co-op")
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("doctor", help="read the Proton session and the last checkpoint")
    b = sub.add_parser("build", help="build the Frosty mod for the party")
    b.add_argument("--game", type=Path, help="game installation (default: the running process)")
    b.add_argument("--members", nargs="+", default=DEFAULT_PARTY)
    b.add_argument("--out", type=Path, default=BUILD)
    i = sub.add_parser("install", help="write the data folder the game loads with -dataPath")
    i.add_argument("--game", type=Path, help="game installation (default: the running process)")
    i.add_argument("--pack", type=Path, default=BUILD)
    i.add_argument("--out", type=Path, help="destination (default: <game>/ModData/" + PACK_NAME + ")")
    i.add_argument("--remove", action="store_true", help="delete the generated folder")
    h = sub.add_parser("host", help="open the order session")
    h.add_argument("--pack", type=Path, default=BUILD)
    h.add_argument("--bind", default="127.0.0.1")
    h.add_argument("--port", type=int, default=43117)
    h.add_argument("--dry-run", action="store_true", help="log orders in a simulation")
    h.add_argument("--wait-focus", type=float, default=0, metavar="SECONDS",
                   help="wait for the game window to get focus before refusing the order (testing on one machine)")
    j = sub.add_parser("join", help="take the companion the invite reserves")
    j.add_argument("host")
    j.add_argument("--port", type=int, default=43117)
    args = parser.parse_args()
    if args.command == "doctor":
        doctor()
    elif args.command == "build":
        pack = build(game_root(args.game), [x.lower() for x in args.members], args.out)
        print(f"{args.out / MOD_NAME}  {', '.join(pack['companions'])}")
    elif args.command == "install":
        install_pack(args)
    else:
        asyncio.run(host(args) if args.command == "host" else join(args))


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
    except (OSError, ValueError, EOFError, ImportError) as exc:
        sys.exit(str(exc) or "Conexão encerrada")
