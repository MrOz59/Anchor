// The focus the game's input thread sees.
//
// Every frame the game's input thread asks GetFocus() and reads its gamepads (XInputGetState) only
// when that returns a window. That thread shares the window thread's input state for a few frames
// at start (AttachThreadInput) and then leaves it; on Windows it keeps seeing the focus, on Wine
// before 11.16 (Wine bug 47070) GetFocus() returns NULL from then on, so the game stops reading the
// gamepad after about ten frames. Both Protons the mod knows are on Wine 11.0.
//
// Helm stands in front of GetFocus: when the thread has no focus of its own but the foreground
// window is the game's, it answers with that window. Other answers pass through.

#pragma once

namespace helm {

bool install_focus();
void log_focus_counts();

}  // namespace helm
