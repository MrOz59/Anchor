# The in-game part: a loader and its mods

The game loads `dinput8.dll` from its folder (`WINEDLLOVERRIDES=dinput8=n,b` under Proton). Ours is
a mod loader: it forwards DirectInput to the system's `dinput8.dll` and loads
`mods\<Name>\<Name>.dll` for every folder of `mods\` next to it. Anchor, the LAN co-op, is the first
mod. The mods change no game code: they only replace entries of method tables, as
[Kyber](https://github.com/ArmchairDevelopers/Kyber) does.

```sh
make -C native -j     # writes build/native/dinput8.dll, mods/Anchor/Anchor.dll and mods/Helm/Helm.dll
```

Install by copying both into the game folder, keeping the `mods` folder:

```text
Dragon Age Inquisition/
  dinput8.dll
  mods/
    loader.log          what the loader loaded
    Anchor/
      Anchor.dll
      anchor-host.log   (or anchor-join.log)
    Helm/
      Helm.dll
      helm.log
```

To turn a mod off, rename its folder to start with `_` (`mods/_Anchor`). The rig (`python -m
anchor.lab run --coop ...`) installs the built files by itself.

## Layout

| Folder | What it holds |
|--------|---------------|
| `loader/` | `dinput8.dll`: forwards `DirectInput8Create`, loads the mods, writes `mods/loader.log` |
| `shared/` | Compiled into every mod. `mod.h`: what the loader and a mod agree on. `game.h`: the reference build, `GAME` addresses and their resolution on other builds. `scan.h`: the signature search, free of Windows for the tests. `exports.h`: standing in front of a system DLL's function through its export table |
| `mods/anchor/` | Anchor, the LAN co-op: one module per feature (below), and its `signatures.inc` |
| `mods/helm/` | Helm, gamepads (below) |
| `vendor/monocypher/` | [Monocypher](https://monocypher.org) 4.0.2, unchanged (provenance in `SOURCE.txt`) |
| `tests/` | Tests of the parts free of Windows, built and run on this machine by `make -C native test` |

### The loader and a mod

A mod exports `ModLoad`. The loader calls it at once, as the game loads `dinput8.dll`: before the
game's own code runs, and under the loader lock. A mod may also export `ModGameRunning`, called once
on the game's first `DirectInput8Create`, on the game's thread, when its code runs (and is decrypted on
a protected build). Folders are loaded in alphabetical order. A mod that fails to load does not stop
the others. The details are in `shared/mod.h`.

## Helm

The state, the reasons and how to use it are in [../docs/helm.md](../docs/helm.md).

Gamepads, as a compatibility layer: the game keeps reading its pads through XInput, and Helm stands
in front of what it reads. Under Proton two things stop a DualShock 4 (or any pad) from working:

- **Focus.** The game's input thread reads XInput only while `GetFocus()` returns a window. Wine
  before 11.16 returns NULL there once that thread leaves the window thread's input state (Wine bug
  47070), so the game stops reading after about ten frames. `focus.cpp` answers with the game's
  window when the game is in front.
- **XInput pads only.** The game uses XInput (`xinput9_1_0.dll`) for pads marked as XInput. By
  default Proton passes a DualShock 4 as plain HID, and the game never reads it. With
  `PROTON_PREFER_SDL=1` Wine shows it as an XInput pad. Next step: SDL3 inside Helm, reading the pad
  itself, so that this setting is not needed.

`xinput.cpp` stands in front of `xinput9_1_0.dll` only: Wine's passes its calls on to `xinput1_3.dll`,
so standing in front of that one too would send each call back to Helm. The game must be in gamepad
mode (Options, or `GstInput.GamePad 1` in `ProfileOptions_profile`). `HELM_PROBE=1` logs how the game
enumerates devices (SetupAPI, HID, Raw Input). Both installs run Wine 11.0.

## Anchor's modules

Each module in `mods/anchor/` is one feature: a `.cpp` with its code and a `.h` with what the other
modules use. Everything else in the `.cpp` is `static`.

| Module | What it does |
|--------|--------------|
| `core` | The game's measures, the lock, the mode (host or guest), `replace_method`, `field<T>`, and helpers for the engine's messages and containers |
| `log` | The log file next to `Anchor.dll`, call stacks, the fault logger |
| `main` | `ModLoad` (reads the environment, measures the game, starts or waits), `ModGameRunning` (resolves the addresses on another build, then starts), `start()` (calls each module's `install_*`) |
| `resolve` | Anchor's signature table and its call into `shared/game.h` |
| `net` | UDP twins of the engine's memory sockets: the server reachable over the network, a guest's client connected to it |
| `secure` | Every datagram sealed with the key from `ANCHOR_KEY`; the others dropped before anything reads them; the network simulator (`ANCHOR_NETEM`) |
| `seal` | The sealed datagrams' format (ChaCha20-Poly1305, Argon2id, replay window), free of Windows for the tests |
| `bounds` | Checks on the pieces of the DLLs' transfers, free of Windows for the tests |
| `side_channel` | The DLLs' own datagrams on the game's socket: transfers in pieces, versioned snapshots (`Mirror`), the dispatch of each kind |
| `join` | A guest joining from the main menu: the hello, connecting, undoing the level's blocks |
| `travel` | Region changes: the host's server stops, the guest follows the host |
| `party` | Host: a party member for each guest, switching members, the party's update |
| `bodies` | Host: guests' own characters as party members (bodies, builds, spawners) |
| `characters` | Custom characters: the creator's data and face, the files in `Documents\...\Co-op` |
| `creator` | The character creator: a new character's data, face and build |
| `faces` | Face records, and the guests' faces on their characters |
| `armor` | Armor made for the body that wears it |
| `paperdoll` | Host: the paperdoll scene of guests' characters |
| `screens` | Character Record and Inventory with more than one player |
| `guest_screens` | A guest's own Character Record and Inventory |
| `record_header` | The screens' header and "Equipped by" for a guest's character |
| `backpack` | The party's backpack on a guest's game |
| `journal` | The journal on a guest's game: states, hidden and closed entries |
| `map` | Map pins, dynamic pins and the sub-area name on a guest's game |
| `fog` | A map's fog of war on a guest's game |
| `rules` | Server rules: conversations belong to the host, no pause, no leash, level events fire once |
| `saves` | Saving and loading stay with the host |
| `plot` | Plot flags on a guest's game, which has no plot system |
| `ui` | UI messages, UI graphs (HUD, overlay), the HUD's visibility, the pause |
| `hud` | The party HUD's update (each client's per-frame hub), the portraits' ring |
| `packet_trace` | Diagnostics (`ANCHOR_TRACE`): packets the game cannot read, ghosts, packet fates |
| `diag` | Diagnostics: sub-levels, how the server is made, network traffic (`ANCHOR_TRAFFIC=1`) |

`traffic_tables.h` is generated by `tools/re/traffic_tables.py`, `signatures.inc` by
`tools/re/signatures.py` (see Addresses).

## Conventions

- **Hooks.** A module installs its own hooks in an `install_*()` (or `watch_*()`) function, which
  `start()` in `main.cpp` calls once the addresses are known and `right_game()` has checked them.
  The original method is stored before the table entry changes, and most installs first check that
  the entry still holds the expected address. Two mods that replace the same entry would conflict:
  the second would find the first one's hook there.
- **Per-frame work** goes through the hubs: the client's party HUD update (`party_hud_update_hook` in
  `hud.cpp`) and the server's party update (`party_update_hook` in `party.cpp`).
- **Threads.** Socket hooks run on the network thread, the HUD update on the client's thread, the
  party update on the server's. State shared between them is guarded by `g_lock`; the comments say
  which thread calls what and when the lock must be held.
- **Addresses** are named variables (`k...`) next to the code that uses them, with what they are in
  a comment, declared `GAME` with their value in the reference build (patch 11, build 922724), as in
  `GAME uintptr_t kTreeInsert = 0x142FDC766;`. Never write a game address as a literal in an
  expression. After adding or changing one, rebuild and regenerate the signatures (below). What we
  know of the engine is in [../docs/server.md](../docs/server.md).
- **What comes from the network** is checked before use, in 64 bits where sizes add up
  (`piece_fits` in `bounds.h`); anything that reaches the game's own readers passed the seal first.
- **Language.** Comments and logs are in English.

## Addresses on other builds

Every `GAME` variable lands in its mod's `.gaddr` section. On the reference build a mod can start
in `ModLoad`, as the game loads. On any other build it waits for `ModGameRunning`, because the code
of a protected build is only decrypted once it runs. Then `shared::resolve_game_addresses`
(`shared/game.cpp`) looks each address up by signature (`shared/scan.cpp`, about 0.3 s for the whole
image) and rewrites every `.gaddr` word with its address on this build. If any address is missing
or ambiguous, it logs which ones and the mod does nothing. Anchor's `right_game()` then checks a few
method tables before the first hook.

Each mod has its own signatures (`signatures.inc`), from the reference build's memory image
(`build/dump/image.bin`, `tools/re/dump.py`). Each address has up to three, of these kinds:

- the bytes at the address;
- an instruction that refers to it (a call, or a RIP-relative load);
- for the few that no code refers to:
  - the method table that alone holds one of its functions ("holder");
  - a pointer read in a table;
  - an offset from a neighbour.

Patterns are whole instructions of one function (`.pdata` gives the functions), and never the
padding between functions: that padding differs between builds. The bytes that depend on where
things sit are wildcards: branch targets, RIP-relative displacements, and image addresses.

Memory images of other builds (`build/dump-<build>/image.bin`, from `tools/re/dump_image.py` with
the game at its title screen) make the signatures better. The generator pairs the two builds'
functions by the sequence of their sizes, and their instructions by shape. That gives where each
address should be. It keeps only patterns that occur once there too and find that place. For method
tables, it also checks that the entries lead to the same code. The EA app's build (923305) is
checked this way.

After changing addresses:

```sh
make -C native -j && build/venv/bin/python tools/re/signatures.py && make -C native -j test
```

By default the generator reads `build/native/mods/Anchor/Anchor.dll` and writes
`mods/anchor/signatures.inc`. For another mod, pass its DLL and its `signatures.inc`. It also
writes a summary in `build/signatures-report.txt`, including the addresses that only an offset
finds. Then `scan_test` resolves Anchor's whole table over the dump: every address must come out as
itself. In the game, `ANCHOR_SCAN=1` makes the reference build take the same path as any other build,
and Anchor's log says whether each signature found its own address.
