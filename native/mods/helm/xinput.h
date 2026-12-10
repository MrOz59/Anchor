// Helm in front of XInput: the game reads its gamepads through XInput (xinput9_1_0.dll on both
// builds the mod knows), whose functions its copy protection looks up after the loader has loaded
// Helm. Helm points those exports at its own functions first (shared/exports.h), so every gamepad
// read and rumble of the game passes through here.

#pragma once

namespace helm {

// Stands in front of the XInput DLLs. Before the game has looked them up: from ModLoad.
bool install_xinput();

// What went through, for the log.
void log_xinput_counts();

}  // namespace helm
