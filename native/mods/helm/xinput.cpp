// Helm in front of XInput: see xinput.h.
//
// For now every call goes on to Wine's XInput unchanged and is counted: the first step is to see that
// the game's reads come through here on every build.

#include "xinput.h"

#include <windows.h>
#include <xinput.h>

#include "../../shared/exports.h"
#include "log.h"

namespace helm {

namespace {

typedef DWORD(WINAPI* GetStateFn)(DWORD, XINPUT_STATE*);
typedef DWORD(WINAPI* SetStateFn)(DWORD, XINPUT_VIBRATION*);
typedef DWORD(WINAPI* GetCapabilitiesFn)(DWORD, DWORD, XINPUT_CAPABILITIES*);

GetStateFn g_get_state = nullptr;
SetStateFn g_set_state = nullptr;
GetCapabilitiesFn g_get_capabilities = nullptr;

volatile LONG g_get_state_calls = 0, g_set_state_calls = 0, g_get_capabilities_calls = 0;
volatile LONG g_connected[XUSER_MAX_COUNT] = {};

DWORD WINAPI helm_get_state(DWORD user, XINPUT_STATE* state) {
    if (InterlockedIncrement(&g_get_state_calls) == 1) log_line("the game reads its first gamepad state (user %lu)", user);
    DWORD result = g_get_state ? g_get_state(user, state) : ERROR_DEVICE_NOT_CONNECTED;
    if (user < XUSER_MAX_COUNT) {
        LONG now = result == ERROR_SUCCESS;
        if (InterlockedExchange(&g_connected[user], now) != now)
            log_line("XInput user %lu: %s", user, now ? "connected" : "not connected");
    }
    return result;
}

DWORD WINAPI helm_set_state(DWORD user, XINPUT_VIBRATION* vibration) {
    if (InterlockedIncrement(&g_set_state_calls) == 1) log_line("the game sets its first rumble (user %lu)", user);
    return g_set_state ? g_set_state(user, vibration) : ERROR_DEVICE_NOT_CONNECTED;
}

volatile LONG g_capability_answers[XUSER_MAX_COUNT] = {-1, -1, -1, -1};

DWORD WINAPI helm_get_capabilities(DWORD user, DWORD flags, XINPUT_CAPABILITIES* capabilities) {
    if (InterlockedIncrement(&g_get_capabilities_calls) == 1)
        log_line("the game asks for its first gamepad capabilities (user %lu, flags %lx)", user, flags);
    DWORD result = g_get_capabilities ? g_get_capabilities(user, flags, capabilities) : ERROR_DEVICE_NOT_CONNECTED;
    if (user < XUSER_MAX_COUNT) {
        // Log each user's answer when it changes: the code, and for a pad its type, subtype and flags.
        LONG answer = result == ERROR_SUCCESS && capabilities
                          ? (LONG)(capabilities->Type << 24 | capabilities->SubType << 16 | capabilities->Flags)
                          : (LONG)(0x40000000 | (result & 0xFFFF));
        if (InterlockedExchange(&g_capability_answers[user], answer) != answer) {
            if (result == ERROR_SUCCESS && capabilities)
                log_line("XInputGetCapabilities(user %lu, flags %lx): type %u subtype %u flags %x", user, flags,
                         capabilities->Type, capabilities->SubType, capabilities->Flags);
            else
                log_line("XInputGetCapabilities(user %lu, flags %lx): error %lu", user, flags, result);
        }
    }
    return result;
}

// Points one XInput DLL's exports at Helm's functions; keeps the first originals found.
bool stand_in_front_of(const wchar_t* name) {
    HMODULE module = LoadLibraryW(name);
    if (!module) return false;
    void* get = shared::redirect_export(module, "XInputGetState", (void*)helm_get_state);
    void* set = shared::redirect_export(module, "XInputSetState", (void*)helm_set_state);
    void* caps = shared::redirect_export(module, "XInputGetCapabilities", (void*)helm_get_capabilities);
    if (!g_get_state && get) g_get_state = (GetStateFn)get;
    if (!g_set_state && set) g_set_state = (SetStateFn)set;
    if (!g_get_capabilities && caps) g_get_capabilities = (GetCapabilitiesFn)caps;
    log_line("in front of %ls: XInputGetState %s, XInputSetState %s, XInputGetCapabilities %s", name,
             get ? "yes" : "no", set ? "yes" : "no", caps ? "yes" : "no");
    return get && set && caps;
}

}  // namespace

bool install_xinput() {
    // Only the DLL the game uses. Wine's xinput9_1_0 passes its calls on to xinput1_3: standing in
    // front of that one too made each call come back to Helm until the thread's stack ran out.
    // xinput1_3 and xinput1_4 stay as they are (and are what a backend may read real pads with).
    return stand_in_front_of(L"xinput9_1_0.dll");
}

void log_xinput_counts() {
    log_line("XInput calls so far: get state %ld, set state %ld, capabilities %ld", g_get_state_calls, g_set_state_calls,
             g_get_capabilities_calls);
}

}  // namespace helm
