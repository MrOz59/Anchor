# Helm: gamepads

Helm is a mod for Dragon Age: Inquisition under Proton. It makes gamepads work the same way on every
copy of the game and every Proton, starting with the DualShock 4. The game keeps reading its pads its
own way, through XInput. Helm is a compatibility layer in front of what the game reads. It changes no
game code: it points entries of system DLLs' export tables at its own functions (see
[native/README.md](../native/README.md), "Helm").

State on 2026-12-10, tested on the Heroic copy (build 922724, Proton-CachyOS on Wine 11.0) with a
DualShock 4 (USB id 054c:09cc):

| Part | State |
|------|-------|
| The game keeps reading the pad | **Works.** Helm answers the focus question that Wine gets wrong (below). The game reads the pad and sets its rumble about 108 times a second, for as long as it runs. |
| A DualShock 4 seen as a pad | **Works with `PROTON_PREFER_SDL=1`.** Without it the game does not see the pad (below). |
| Helm reading pads itself (SDL3) | **Next.** Helm will read the pads through SDL3 and answer the game's XInput reads with them, so that no Proton setting is needed, and both installs behave the same. |
| Playing with a pad and Anchor together | Being tried by the user. |
| The EA app's copy (build 923305) | Not tried yet. That copy runs on GE-Proton11-1, also Wine 11.0. Heronite already sets `PROTON_PREFER_SDL=1` for the EA app. |

## Why pads fail under Proton

Two things, found by watching the game with Helm's probe and by the reports below.

**The game stops reading after a few frames.** Every frame the game's input thread calls
`GetFocus()`, and it reads the pad (`XInputGetState`) only when that returns a window. At start that
thread shares the window thread's input state (`AttachThreadInput`), then leaves it. On Windows it
still sees the focus. On Wine before 11.16 `GetFocus()` returns NULL from then on, so the game stops
reading the pad about ten frames in (Wine bug 47070). Valve fixed it in Proton Experimental at the
end of August 2026. Both installs here run Wine 11.0. Helm answers `GetFocus()` with the game's
window when the thread has no focus of its own and the game is in front. In a test, about 8500 of
8530 calls in 30 seconds would have returned NULL.

**The game reads XInput pads only.** The game uses XInput (`xinput9_1_0.dll`) for pads marked as
XInput. By default Proton passes a DualShock 4 straight through as a HID device (hidraw), without
that mark. Then the game never calls XInput, and only the device enumeration of DirectInput sees the
pad. With `PROTON_PREFER_SDL=1`, Wine shows the pad through SDL as an XInput gamepad. That is why the
same pad behaved differently in Heroic, which does not set it, and in Heronite, which does.

The game also has a hard switch between keyboard and pad: Options, or `GstInput.GamePad` (0 or 1) in
`Documents\BioWare\Dragon Age Inquisition\Save\ProfileOptions_profile`. It shows Xbox button icons.

## Using it

Install the loader and the mods (see the [README](../README.md), "Installing"). For now, also set:

| Variable | Why |
|----------|-----|
| `WINEDLLOVERRIDES=dinput8=n,b` | Wine loads the loader |
| `PROTON_PREFER_SDL=1` | a DualShock 4 is seen as an XInput pad, until Helm reads it through SDL3 |

Then pick the gamepad in the game's options. `mods/Helm/helm.log` says what Helm stands in front of,
when the game first reads the pad, each pad that connects or leaves, and every 30 seconds how many
reads went through. `HELM_PROBE=1` adds how the game enumerates devices (SetupAPI, HID, Raw Input,
device paths).

## Sources

- [Wine bug 47070: DA: Inquisition can't see gamepad](https://bugs.winehq.org/show_bug.cgi?id=47070):
  the `GetFocus` and `AttachThreadInput` analysis, fixed in Wine 11.16.
- [A community Wine build with a workaround](https://github.com/cammoore1/proton-wine/releases/tag/Workaround-v1.0.1)
  and [DAI-proton-ge-custom](https://github.com/cammoore1/DAI-proton-ge-custom).
- [Proton Experimental's fix for the game's controllers](https://steamdeckhq.com/news/proton-experimental-update-fixes-dragon-age-inquisition/).
- [EA forum: other devices detected before the pad](https://forums.ea.com/discussions/dragon-age-franchise-discussion-en/why-doesnt-dragon-age-inquisition-recognize-any-of-my-pc-controllers/7466283)
  and [`GstInput.GamePad` in the profile](https://forums.ea.com/discussions/dragon-age-franchise-discussion-en/dragon-age-inquisition-pc-not-recognising-controller/7557101).
