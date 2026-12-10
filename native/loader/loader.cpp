// The mod loader: the game loads dinput8.dll from its folder (WINEDLLOVERRIDES=dinput8=n,b under
// Proton). This one forwards DirectInput to the system's dinput8.dll and loads the mods:
// mods\<Name>\<Name>.dll for every folder of mods\, in alphabetical order. A folder whose name starts
// with '_' or '.' is skipped (rename a mod's folder to turn it off). What a mod exports and when each
// is called is in shared/mod.h. It writes mods\loader.log (see open_log).

#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#include "../shared/mod.h"

namespace {

const int kMaxMods = 32;

struct Mod {
    wchar_t name[64];
    wchar_t folder[MAX_PATH];
    HMODULE module;
    ModGameRunningFn game_running;
};

Mod g_mods[kMaxMods];
int g_mod_count = 0;
wchar_t g_game_folder[MAX_PATH];
HANDLE g_log = INVALID_HANDLE_VALUE;
volatile LONG g_running = 0;

void log_line(const char* format, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    char line[1024];
    SYSTEMTIME now;
    GetLocalTime(&now);
    int used = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_list args;
    va_start(args, format);
    int more = vsnprintf(line + used, sizeof line - used - 2, format, args);
    va_end(args);
    used = more < 0 ? used : used + more < (int)sizeof line - 2 ? used + more : (int)sizeof line - 2;
    line[used++] = '\r';
    line[used++] = '\n';
    DWORD written;
    WriteFile(g_log, line, used, &written, nullptr);
}

int compare_names(const void* a, const void* b) {
    return _wcsicmp(((const Mod*)a)->name, ((const Mod*)b)->name);
}

// The mods' folders, sorted by name.
void find_mods() {
    wchar_t pattern[MAX_PATH];
    if (_snwprintf(pattern, MAX_PATH, L"%ls\\mods\\*", g_game_folder) >= MAX_PATH) return;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        log_line("no mods folder next to the game");
        return;
    }
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (found.cFileName[0] == L'.' || found.cFileName[0] == L'_') continue;
        if (wcslen(found.cFileName) >= 64) continue;
        if (g_mod_count == kMaxMods) {
            log_line("more than %d mods: the others are not loaded", kMaxMods);
            break;
        }
        Mod& mod = g_mods[g_mod_count];
        wcscpy(mod.name, found.cFileName);
        if (_snwprintf(mod.folder, MAX_PATH, L"%ls\\mods\\%ls", g_game_folder, mod.name) >= MAX_PATH) continue;
        g_mod_count++;
    } while (FindNextFileW(search, &found));
    FindClose(search);
    qsort(g_mods, g_mod_count, sizeof(Mod), compare_names);
}

void load_mods() {
    int kept = 0;
    for (int i = 0; i < g_mod_count; i++) {
        Mod mod = g_mods[i];
        wchar_t path[MAX_PATH];
        if (_snwprintf(path, MAX_PATH, L"%ls\\%ls.dll", mod.folder, mod.name) >= MAX_PATH) continue;
        // The mod's own folder is searched for the DLLs it needs.
        mod.module = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod.module) {
            log_line("%ls: cannot load %ls.dll (error %lu)", mod.name, mod.name, GetLastError());
            continue;
        }
        ModLoadFn load = (ModLoadFn)(void*)GetProcAddress(mod.module, "ModLoad");
        if (!load) {
            log_line("%ls: exports no ModLoad: unloaded", mod.name);
            FreeLibrary(mod.module);
            continue;
        }
        mod.game_running = (ModGameRunningFn)(void*)GetProcAddress(mod.module, "ModGameRunning");
        ModLoader loader = {sizeof(ModLoader), kModApiVersion, g_game_folder, mod.folder};
        int active = load(&loader);
        log_line("%ls: loaded, %s", mod.name, active ? "active" : "idle");
        g_mods[kept++] = mod;
    }
    g_mod_count = kept;
}

// mods\loader.log, or mods\loader-<process id>.log when another copy of the game running from the same
// folder holds that one.
void open_log() {
    wchar_t path[MAX_PATH];
    if (_snwprintf(path, MAX_PATH, L"%ls\\mods\\loader.log", g_game_folder) >= MAX_PATH) return;
    g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_log != INVALID_HANDLE_VALUE) return;
    if (_snwprintf(path, MAX_PATH, L"%ls\\mods\\loader-%lu.log", g_game_folder, GetCurrentProcessId()) >= MAX_PATH) return;
    g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void start(HMODULE self) {
    DWORD length = GetModuleFileNameW(self, g_game_folder, MAX_PATH);
    if (!length || length >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(g_game_folder, L'\\');
    if (!slash) return;
    *slash = 0;
    open_log();
    // What the game had loaded before us, among the modules mods may want to stand in front of.
    const wchar_t* watched[] = {L"xinput1_3.dll", L"xinput1_4.dll", L"xinput9_1_0.dll", L"hid.dll", L"setupapi.dll"};
    for (const wchar_t* name : watched)
        if (GetModuleHandleW(name)) log_line("already loaded: %ls", name);
    find_mods();
    load_mods();
}

}  // namespace

// --- dinput8.dll: the game only needs DirectInput8Create ---

extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(HINSTANCE instance, DWORD version, REFIID iid,
                                                                   void** out, void* outer) {
    typedef HRESULT(WINAPI * Create)(HINSTANCE, DWORD, REFIID, void**, void*);
    static Create real = nullptr;
    if (!InterlockedExchange(&g_running, 1)) {
        // The game's own code calls this: on a protected build it is decrypted by now.
        for (int i = 0; i < g_mod_count; i++)
            if (g_mods[i].game_running) g_mods[i].game_running();
        log_line("the game runs: %d mods told", g_mod_count);
    }
    if (!real) {
        wchar_t path[MAX_PATH];
        UINT length = GetSystemDirectoryW(path, MAX_PATH);
        if (length && length + 16 < MAX_PATH) {
            wcscpy(path + length, L"\\dinput8.dll");
            HMODULE module = LoadLibraryW(path);
            if (module) real = (Create)(void*)GetProcAddress(module, "DirectInput8Create");
        }
        if (!real) {
            log_line("the system dinput8.dll could not be loaded: %lu", GetLastError());
            return E_FAIL;
        }
    }
    return real(instance, version, iid, out, outer);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        start(self);
    }
    return TRUE;
}
