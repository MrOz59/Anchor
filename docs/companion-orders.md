# Companion orders (the first prototype)

Before LAN co-op, Anchor began as a mod for one game: only the host runs Dragon Age: Inquisition,
and each guest gets a companion and sends it orders over the network. There are two orders per
companion today: **hold position** (`hold`) and **release** (`release`). Both were tested in the
game, including over the network. The guest sees the game through a stream of the host's screen.

## Requirements

- Dragon Age: Inquisition with patch 11, running through Proton
- Python 3.10 or newer (tested on 3.14) and `openssl`
- On the host: `python-xlib`, and the game in **keyboard/mouse** input mode

## Usage

Run the commands in the project folder. With the game open they find the installation by
themselves. With the game closed, pass `--game "<game folder>"` to `build` and `install`.

```sh
python -m anchor doctor      # installation, current save, whether the mod is installed and loaded
python -m anchor build       # writes build/Anchor.fbmod (default: cassandra varric solas)
python -m anchor install     # writes <game>/ModData/Anchor
```

Then close the game and add this launch argument (in Heroic: game settings, Advanced, Game
arguments):

```text
-dataPath ModData/Anchor
```

`install` changes no game file. The folder it writes holds only the modified indexes, one new `cas`
file and links to the rest. To go back to the original game, remove the argument. To delete the
folder, run `python -m anchor install --remove`.

### Keys

| Companion | Hold position | Release  |
|-----------|---------------|----------|
| Cassandra | Numpad 1      | Numpad 2 |
| Varric    | Numpad 3      | Numpad 4 |
| Solas     | Numpad 5      | Numpad 6 |

The order follows the list given to `build --members`.

### Network session

```sh
python -m anchor host                  # on the host, with the game open; prints one invite per companion
python -m anchor join <host address>   # on the guest; asks for the invite and accepts hold, release, quit
```

`host` listens on `127.0.0.1` by default. Use `--bind 0.0.0.0` to accept guests from other machines.
The connection uses TLS and the invite pins the session's certificate. When a guest drops, its
companion is released.

The host presses the order's key in the game window, and only while the window has focus. To test
alone on one machine, use `host --wait-focus 5`: an order waits up to 5 seconds while you switch back
to the game. If the game runs inside gamescope, the desktop's focus does not matter. `host --dry-run`
simulates the orders without touching the game.

## Known limits

- The guest does not see the game through this project. It needs a stream of the host's screen
  (Sunshine/Moonlight, Steam Remote Play or similar).
- **Controller mode is untested.** In that mode the game ignores the keyboard in menus, so the orders
  probably do not arrive. For now the host has to play with keyboard/mouse.
- Only six orders fit (see "How it works"). More orders would need key sequences.
- The story DLC levels (Jaws of Hakkon, The Descent, Trespasser) keep their own copy of the
  companions in a format the installer does not write yet. In those areas the orders may not
  respond.
- In the game's multiplayer, with this data folder, the call, voice and potion shortcuts stop
  responding: the orders use their actions.

## How it works

1. The engine's input action table is full: it takes 78 entries and the game uses 77, and with more
   the game closes at startup. So `build` creates no actions. It takes six actions that only
   multiplayer uses (four calls, voice and potion) and maps them to the numeric keypad.
2. `build` adds to each companion's blueprint two triggers for those actions, wired to the hold
   position and clear objective goals the game already has.
3. `install` points the patch's bundles at the new assets, the way Frosty Mod Manager does, and
   checks the result by reading everything back.
4. `host` receives the guests' orders and presses the matching key in the game window.
