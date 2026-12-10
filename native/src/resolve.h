// The game's addresses on any build. The mod's addresses are those of the reference build (see GAME
// in core.h); on another build they are found by signature (scan.h) and the DLL's .gaddr variables
// are rewritten before anything is hooked.

#pragma once

namespace anchor {

// Measures the running game's image (g_image_end, g_code_start, g_code_end). False if the game is
// not where every build of it loads. *reference: whether it is the reference build.
bool measure_game(bool* reference);

// Finds every address by signature in the running game, which must have started running its own
// code (the image of other builds is only decrypted then). On the reference build it only checks
// that each signature finds its own address, and changes nothing. Elsewhere it rewrites the .gaddr
// variables, or returns false (and changes nothing) if any address is missing or ambiguous.
bool resolve_game_addresses(bool reference);

}  // namespace anchor
