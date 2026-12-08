// Shared by every module: the game build this DLL was made for, the lock and the mode (host or
// guest), method-table hooks, and helpers for the engine's objects, messages and containers.

#include "core.h"

namespace anchor {

CRITICAL_SECTION g_lock;

// Replace one entry of a method table. Returns the previous entry, or null when the table cannot be written.
void* replace_method(uintptr_t table, int slot, void* replacement) {
    void** entry = (void**)table + slot;
    DWORD old;
    if (!VirtualProtect(entry, sizeof *entry, PAGE_READWRITE, &old)) return nullptr;
    void* previous = *entry;
    *entry = replacement;
    VirtualProtect(entry, sizeof *entry, old, &old);
    return previous;
}
bool g_host = false;
int g_trace = 0;

// A file next to the DLL.
void beside_dll(const wchar_t* name, wchar_t* path) {
    DWORD length = GetModuleFileNameW(g_self, path, MAX_PATH);
    while (length && path[length - 1] != L'\\' && path[length - 1] != L'/') length--;
    path[length] = 0;
    if (length + wcslen(name) + 1 < MAX_PATH) wcscat(path, name);
}

void hex_words(const uint32_t* words, char* text) {
    snprintf(text, 33, "%08X%08X%08X%08X", words[0], words[1], words[2], words[3]);
}

void* server_globals() { return *(void**)kServerGlobals; }

int compare_hash_state(const void* a, const void* b) {
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : x > y;
}

int compare_key64(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}

// A tree's nodes in order, at most max of them; returns how many.
uint32_t tree_nodes(char* anchor, char** out, uint32_t max) {
    char* stack[128];
    int depth = 0;
    uint32_t found = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && found < max) {
        if (node && node != anchor) {
            if (depth < 128) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        out[found++] = node;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    return found;
}

// The log is written next to the DLL. Host and guest get their own file, so that two copies of the
// game that run from one folder do not write over each other.
HMODULE g_self = nullptr;  // this DLL

}  // namespace anchor
