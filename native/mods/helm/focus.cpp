// The focus the game's input thread sees: see focus.h.

#include "focus.h"

#include <windows.h>

#include "../../shared/exports.h"
#include "log.h"

namespace helm {

namespace {

typedef HWND(WINAPI* GetFocusFn)(void);

GetFocusFn g_get_focus = nullptr;
volatile LONG g_calls = 0, g_given = 0;

HWND WINAPI helm_get_focus() {
    InterlockedIncrement(&g_calls);
    HWND focus = g_get_focus ? g_get_focus() : nullptr;
    if (focus) return focus;
    HWND foreground = GetForegroundWindow();
    DWORD process = 0;
    if (!foreground || !GetWindowThreadProcessId(foreground, &process) || process != GetCurrentProcessId()) return nullptr;
    if (InterlockedIncrement(&g_given) == 1)
        log_line("a thread without focus asked for it while the game is in front: given the game's window");
    return foreground;
}

}  // namespace

bool install_focus() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) user32 = LoadLibraryW(L"user32.dll");
    g_get_focus = (GetFocusFn)shared::redirect_export(user32, "GetFocus", (void*)helm_get_focus);
    log_line(g_get_focus ? "in front of user32.dll: GetFocus" : "cannot stand in front of user32.dll's GetFocus");
    return g_get_focus != nullptr;
}

void log_focus_counts() {
    log_line("GetFocus calls so far: %ld, %ld of them answered with the game's window", g_calls, g_given);
}

}  // namespace helm
