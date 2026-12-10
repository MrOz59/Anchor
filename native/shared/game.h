// What every mod shares about the game: where it is loaded, the build its addresses come from, and
// how those addresses are found on other builds.
//
// Every address in the game's executable is written as it is in the reference build (patch 11,
// build 922724, the Heroic copy) and declared GAME, as in `GAME uintptr_t kTreeInsert = 0x142FDC766;`:
// a variable in the mod's .gaddr section. On any other build resolve_game_addresses finds each one by
// signature (scan.h, tools/re/signatures.py) and rewrites these variables in place before the mod
// hooks anything, so the code that uses them never changes.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "scan.h"

#define GAME static __attribute__((section(".gaddr"), used))

namespace shared {

const uintptr_t kImageBase = 0x140000000;     // every build loads here (no ASLR)
const uint32_t kReferenceTimestamp = 0x55D7832F;
const uint32_t kReferenceSize = 0x64AB000;

struct GameImage {
    bool reference;                  // the reference build
    uintptr_t end;                   // the end of its image
    uintptr_t code_start, code_end;  // the span of its executable pages
};

// Measures the running game. False if it is not loaded where every build is.
bool measure_game(GameImage* image);

typedef void (*LogFn)(const char* format, ...);

// Finds every address of `signatures` in the running game, whose code must already run (on another
// build it is only decrypted then). On the reference build it only checks that each signature finds
// its own address and changes nothing. Elsewhere it rewrites the .gaddr words of `module` (a mod's
// HMODULE), or returns false and changes nothing if any address is missing or ambiguous.
bool resolve_game_addresses(void* module, const Signature* signatures, size_t count, bool reference, LogFn log);

}  // namespace shared
