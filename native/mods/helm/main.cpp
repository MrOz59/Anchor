// Helm: gamepads for the game through SDL3, as a compatibility layer. A mod the loader
// (native/loader) loads as mods\Helm\Helm.dll.
//
// The game keeps reading its gamepads its own way, through XInput. Helm stands in front of XInput
// (xinput.h) and will answer with the state of the gamepads SDL3 reads (DualShock 4 and other
// modern pads), so both builds behave the same whatever Proton makes of the pad. It changes no game
// code.

#include <windows.h>

#include "../../shared/mod.h"
#include "focus.h"
#include "log.h"
#include "probe.h"
#include "xinput.h"

using namespace helm;

static HMODULE g_self = nullptr;

// --- What the loader calls (shared/mod.h) ---

MOD_EXPORT int ModLoad(const ModLoader*) {
    open_log(g_self);
    bool active = install_xinput();
    install_focus();
    char probe[4] = "";
    if (GetEnvironmentVariableA("HELM_PROBE", probe, sizeof probe) && probe[0] == '1') install_probe();
    log_line(active ? "Helm stands in front of XInput" : "Helm found no XInput to stand in front of: doing nothing");
    return active ? 1 : 0;
}

static DWORD WINAPI keep_counting(void*) {
    for (;;) {
        Sleep(30000);
        log_xinput_counts();
        log_focus_counts();
    }
}

MOD_EXPORT void ModGameRunning() {
    log_line("the game runs");
    log_xinput_counts();
    HANDLE thread = CreateThread(nullptr, 0, keep_counting, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        g_self = self;
    }
    return TRUE;
}
