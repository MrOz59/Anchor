// Shared by every module: the game build this DLL was made for, the lock and the mode (host or
// guest), method-table hooks, and helpers for the engine's objects, messages and containers.

#pragma once

#include <winsock2.h>
#include <windows.h>
#include <utility>
#include <shlobj.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace anchor {

const uintptr_t kImageBase = 0x140000000;
const uint32_t kImageTimestamp = 0x55D7832F;
const uint32_t kImageSize = 0x64AB000;
const uintptr_t kCodeStart = 0x142ECE000;  // the game's code, as decrypted in memory
const uintptr_t kCodeEnd = 0x144BCE000;
extern CRITICAL_SECTION g_lock;
void* replace_method(uintptr_t table, int slot, void* replacement);
extern bool g_host;
extern int g_trace;
void beside_dll(const wchar_t* name, wchar_t* path);
void hex_words(const uint32_t* words, char* text);
const uintptr_t kServerGlobals = 0x142A521E0;  // pointer: +8 message dispatcher, +0x60 players, +0x68 connections
const uintptr_t kPostMessage = 0x14304BB4D;    // void(dispatcher, message)
const uintptr_t kStringRelease = 0x143010A8C;    // releases the string at fade message +0x48

struct Vector {
    char* begin;
    char* end;
    char* capacity;
};

template <typename T>
T& field(void* object, int offset) {
    return *(T*)((char*)object + offset);
}

void* server_globals();
typedef uintptr_t (*PartyHandlerFn)(void* self, void* message);
typedef uintptr_t (*EntityEventFn2)(void* entity, void* event);
const uintptr_t kClientGlobals = 0x1429C2A50;  // pointer: +8 the client's message dispatcher
const uintptr_t kAllocate = 0x142FDDD27;       // void*(size, arena)
const uintptr_t kMessageArena = 0x1426C6350;
const uintptr_t kStringAssign = 0x143013F60;    // void(string, const char*, length)
typedef uintptr_t (*ClientPartyHandlerFn)(void* self, void* message);
typedef uintptr_t (*PaperdollListenerFn)(void* self, void* message);
int compare_hash_state(const void* a, const void* b);
int compare_key64(const void* a, const void* b);

// The game's EASTL red-black trees: node right +0, left +8, parent and colour +0x10, key from +0x18;
// anchor rightmost +0, leftmost +8, root +0x10 (and colour), size +0x18, allocator +0x20.
const uintptr_t kTreeAllocate = 0x143003BE5;  // (allocator, size, alignment, 0, 0)
const uintptr_t kTreeInsert = 0x142FDC766;    // (node, parent, anchor, side 0 left / 1 right)
const uintptr_t kTreeErase = 0x142FDC341;     // (node, anchor): unlinks the node and rebalances
const uintptr_t kTreeFree = 0x1430040AB;      // (allocator, node, size)
uint32_t tree_nodes(char* anchor, char** out, uint32_t max);
extern HMODULE g_self;

}  // namespace anchor
