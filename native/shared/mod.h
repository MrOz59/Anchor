// What the loader (dinput8.dll, native/loader) and a mod agree on.
//
// The loader loads mods\<Name>\<Name>.dll for every folder of mods\ next to it, in alphabetical
// order (a folder whose name starts with '_' or '.' is skipped), and calls what the mod exports:
//
//   int ModLoad(const ModLoader* loader)
//       At once, while the game loads the loader: before the game's own code runs, and under the
//       loader lock (start no thread that must run before this returns). On a protected build the
//       game's code is still encrypted here. Returns nonzero if the mod is active.
//   void ModGameRunning(void)
//       Once, on the game's first call to DirectInput8Create, on the game's thread: its code now
//       runs (decrypted on every build). Optional.
//
// A mod that lacks ModLoad is unloaded; one that fails does not stop the others.

#pragma once

#include <stdint.h>

const uint32_t kModApiVersion = 1;

struct ModLoader {
    uint32_t size;               // sizeof(ModLoader), for later additions
    uint32_t version;            // kModApiVersion
    const wchar_t* game_folder;  // where the game and the loader are, without a trailing backslash
    const wchar_t* mod_folder;   // the mod's own folder (mods\<Name>), without a trailing backslash
};

typedef int (*ModLoadFn)(const ModLoader* loader);
typedef void (*ModGameRunningFn)(void);

#define MOD_EXPORT extern "C" __declspec(dllexport)
