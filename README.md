# Anchor

LAN co-op for the Dragon Age: Inquisition campaign on Linux (Proton), named after the Anchor, the
mark on the Inquisitor's hand. Each player runs their own copy of the game, and the copies connect
through the game's own netcode: the campaign's server runs in the host's game, and the guest's game
joins it as a second client, with a character of its own.

**Not playable end to end yet.** Tested with two copies of the game on one machine, over the LAN
address:

- the guest makes a character in the game's character creator and joins the host's campaign with it;
  the character, its sheet and its progression are kept per campaign;
- both players move in the same world and switch characters through the portraits;
- the guest's Character Record and Inventory work, with the party's shared backpack;
- the guest's map, journal, Codex, quest tracker and mini map show the host's campaign;
- the guest follows the host through region changes; saving and loading stay with the host.

Not done yet: the guest's side of conversations, the guest in hubs (Haven, Skyhold), stores and
crafting with a guest, and the guest's fast travel. The full state is in
[docs/lan-coop.md](docs/lan-coop.md).

Each player needs their own copy of the game. Anchor does not touch the copy protection or the EA
login.

## How it works

The campaign already runs as a server and a client inside one process, talking through "memory
sockets". Anchor is a mod that our loader, loaded by the game in place of `dinput8.dll`, loads from
`mods/Anchor/` (see [native/README.md](native/README.md)). It gives each memory
socket a real UDP socket. It does not patch the game's code: like
[Kyber](https://github.com/ArmchairDevelopers/Kyber), it only replaces entries of method tables.
Where single player reads the server's state directly (the map's fog, the journal, the backpack and
so on), the two DLLs copy that state over a channel of their own. Every datagram between the games is
encrypted and authenticated with a key made from a passphrase the players share (`ANCHOR_KEY`), so
nobody else on the network can talk to the games or read their traffic.

## Layout

| Path | What it holds |
|------|---------------|
| `native/` | The in-game part, built with mingw-w64: the mod loader (`native/loader/`), what mods share (`native/shared/`), and Anchor, one module per feature in `native/mods/anchor/` (index in [native/README.md](native/README.md)) |
| `anchor/` | Python: the in-game test rig (`anchor.lab`), access to the game's memory, and the first prototype (companion orders: mod builder, installer and network session) |
| `tools/re/` | Reverse-engineering helpers that work on a memory dump of the running game |
| `tests/` | Unit tests |
| `docs/` | [lan-coop.md](docs/lan-coop.md) (state and how to try it), [server.md](docs/server.md) (how the campaign server works), [companion-orders.md](docs/companion-orders.md) (the first prototype) |
| `build/` | Everything generated, not versioned: the DLL, memory dumps, test saves, the second game's Wine prefix, screenshots |

## Requirements

- Dragon Age: Inquisition with patch 11, running through Proton (tested with Heroic, on build 922724;
  other builds are handled by signature, see [native/README.md](native/README.md))
- mingw-w64, to build the DLL
- Python 3.10 or newer (tested on 3.14). The test rig needs `python-xlib`, `Pillow`, `cryptography`
  and gamescope; `tools/re/` needs `numpy` and `capstone` (see `pyproject.toml`)

## Building

```sh
make -C native -j     # writes build/native/dinput8.dll (the loader) and build/native/mods/Anchor/Anchor.dll
make -C native test   # tests of the parts that need neither the game nor Windows
```

How to run it on the host and on the guest is in [docs/lan-coop.md](docs/lan-coop.md).

## Development

```sh
python -m unittest discover -s tests
DAI_GAME="<game folder>" python -m unittest discover -s tests   # includes the checks against the real game
```

`python -m anchor.lab` is the in-game test rig. It uses Heroic's configuration to open the game in
a headless gamescope session, with its own keyboard, mouse and capture, without taking the desktop's
focus. On closing, it puts the saves folder back as it was.

The game's "Continue" opens the slot the profile recorded last, not the newest file. So the rig
copies into the game, only during the test, the set in `build/test-saves`: a save and the two
`ProfileOptions` files written in the same session.

```sh
python -m anchor.lab run &            # opens the game with the mod (--stock opens it without, --visible shows the window)
python -m anchor.lab resume           # passes the title screen and loads the last save
python -m anchor.lab key KP_1         # presses keys (X11 keysym names)
python -m anchor.lab shot             # saves a PNG in build/shots
python -m anchor.lab stop             # closes the game, killing it if it hangs
```

The rig also puts the saves back when `run` is interrupted. If it is killed, the copy from before
the session stays in `build/saves-host-*` (or `saves-guest-*`), and the rig opens no other session
until you check it and run `python -m anchor.lab restore-saves`.

The rig expects the game in keyboard/mouse mode, at the default 1280x720 resolution, and the clicks
of `resume` depend on that.

For LAN co-op the rig opens the host and, with `--guest`, a second copy of the game in a Wine prefix
of its own (`build/guest-prefix`, copied from the game's prefix on first use):

```sh
python -m anchor.lab run --coop host &                # host, with the DLL
python -m anchor.lab resume                           # loads the test save
python -m anchor.lab probe <this machine's address>   # asks for a connection over UDP; prints the server's challenge
python -m anchor.lab --guest run --coop join:<this machine's address>:25200 &
python -m anchor.lab --guest click 640 550            # on the guest's title screen: it connects 3 s later
python -m anchor.lab --guest shot                     # shot, key, click, status and stop accept --guest
```

Use the machine's network address, not `127.0.0.1`: what goes to loopback stays in the memory
sockets. `--trace N` logs the first N packets of each direction and turns on the DLL's diagnostics:
every 10 seconds, how many datagrams passed and the fate of the replicated objects' packets
(delivered, lost, forgotten). It also logs the packets the game cannot read to the end, and which
part of the reading failed. `ANCHOR_TRAFFIC=1` in the environment logs the network messages each
game sends, by type (see [docs/server.md](docs/server.md)). The rig copies the loader and the mods
to the game folder (`dinput8.dll`, `mods/`); delete both there when you are done.

The executable is encrypted on disk, so code analysis uses a copy of the running game's memory.
`lab run` gives access to that memory (`anchor/memory.py`), and `tools/re/` has the rest:

```sh
python tools/re/dump.py                       # with the game open: build/dump/image.bin and types.json
python tools/re/x.py str MemorySocket         # where a string is used
python tools/re/x.py flow 0x143b5cae3         # disassembles a function (needs the capstone package)
python tools/re/msgs.py build                 # the engine's message table: build/dump/messages.json
python tools/re/msgs.py who MessageName       # who builds the message and where its type is compared
python tools/re/names.py 38e42778             # names a hash (message, category, event); --log FILE names a whole log
python tools/re/dump_image.py                 # another build's image (build/dump-<build>/image.bin), to check signatures on
build/venv/bin/python tools/re/signatures.py  # signatures of Anchor's addresses: native/mods/anchor/signatures.inc
```
