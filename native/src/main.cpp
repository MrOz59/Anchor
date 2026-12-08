// Anchor: the in-game part, loaded by the game as dinput8.dll.
//
// The campaign runs a server and a client in one process. They talk through "memory sockets":
// an in-process stand-in for UDP, where a packet is queued under its destination port. This DLL
// gives a memory socket a real UDP socket on the same port number (its "twin"), so that the
// campaign server can be reached from another machine and a client can reach a server on one:
//   - a packet sent to an address that is not this machine's loopback leaves through the twin;
//   - when a memory socket has nothing queued, it receives from its twin.
//
// It is loaded in place of dinput8.dll (WINEDLLOVERRIDES=dinput8=n,b under Proton) and changes no
// game code: it only replaces entries in method tables.
//
// Settings come from the environment:
//   ANCHOR=host[:port]   also open the twin of the server socket (default port 25200) at once,
//                          so that the server hears clients it has never sent anything to
//   ANCHOR_KEY=passphrase the same on every player's game (8 to 255 characters): the datagrams
//                          between the games are encrypted and authenticated with a key made from it
//                          (see secure.cpp); without it the DLL does nothing
//   ANCHOR=join          the above rules, and a client started with -Client.ServerIp <address>
//                          connects through memory sockets (so through UDP) to that address, with
//                          the host's packet encoding and the host's frame size (see net.cpp)
//   ANCHOR_TRACE=n       diagnostics: log the first n packets of each direction as hex; when this
//                          side sends a disconnect, the last packets it received and the call stack;
//                          packets the game cannot read to their end, and which part failed; and
//                          every 10 seconds, datagrams per UDP port and the fate of ghost packets
// Without ANCHOR the DLL only forwards DirectInput.

#include "core.h"
#include "armor.h"
#include "backpack.h"
#include "bodies.h"
#include "creator.h"
#include "diag.h"
#include "fog.h"
#include "guest_screens.h"
#include "hud.h"
#include "join.h"
#include "journal.h"
#include "log.h"
#include "map.h"
#include "net.h"
#include "packet_trace.h"
#include "paperdoll.h"
#include "party.h"
#include "plot.h"
#include "record_header.h"
#include "rules.h"
#include "saves.h"
#include "secure.h"
#include "screens.h"
#include "travel.h"
#include "ui.h"

namespace anchor {

static bool right_game() {
    HMODULE exe = GetModuleHandleW(nullptr);
    if ((uintptr_t)exe != kImageBase) return false;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)exe;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)((const uint8_t*)exe + dos->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kImageTimestamp || nt->OptionalHeader.SizeOfImage != kImageSize) return false;
    void** socket = (void**)kMemorySocketMethods;
    void** client = (void**)kClientNetMethods;
    return (uintptr_t)socket[kDestroySlot] == kMemorySocketDestroy && (uintptr_t)socket[kSendSlot] == kMemorySocketSend &&
           (uintptr_t)socket[kReceiveSlot] == kMemorySocketReceive && (uintptr_t)client[kSetupSlot] == kClientNetSetup &&
           (uintptr_t)client[kLostSlot] == kClientNetLost;
}

static void setup(HMODULE self) {
    char mode[64] = "";
    GetEnvironmentVariableA("ANCHOR", mode, sizeof mode);
    if (!mode[0]) return;
    g_self = self;
    InitializeCriticalSection(&g_lock);
    bool host = strncmp(mode, "host", 4) == 0 && (mode[4] == 0 || mode[4] == ':');
    open_log(self, host);
    char trace[16] = "";
    if (GetEnvironmentVariableA("ANCHOR_TRACE", trace, sizeof trace)) g_trace = atoi(trace);
    if (!host && strncmp(mode, "join:", 5) == 0 && strlen(mode + 5) < sizeof g_join_address) strcpy(g_join_address, mode + 5);
    if (!host && strcmp(mode, "join") != 0 && !g_join_address[0]) {
        log_line("unknown ANCHOR mode '%s': doing nothing", mode);
        return;
    }
    if (host && mode[4] == ':') g_port = atoi(mode + 5);
    if (g_port < 1 || g_port > 65535) {
        log_line("bad port in ANCHOR='%s': doing nothing", mode);
        return;
    }
    if (!right_game()) {
        log_line("this is not the game build the mod was made for (patch 11, build 922724): doing nothing");
        return;
    }
    if (!install_seal()) return;
    g_host = host;
    if (!install_sockets() || !install_follow_host()) {
        log_line("cannot change a method table: %lu", GetLastError());
        return;
    }
    if (g_trace) {
        install_packet_trace();
        install_client_party_trace();
    }
    install_fault_logger();
    install_conversations();
    if (host) install_no_leash();
    install_ui_state_watch();
    install_ui();
    install_party_hud();
    if (host) install_event_syncs();
    if (host && g_trace) install_paperdoll_trace();
    install_server_trace();
    install_traffic();
    if (!host) watch_plot_flags();
    if (g_trace) install_sublevel_trace();
    if (host) install_blueprint_guard();
    if (host && g_trace) install_brain_trace();
    install_paperdoll_screens();
    watch_saves(host);
    watch_inventories(host);
    watch_maps(host);
    watch_journal(host);
    if (g_trace) install_map_name_trace();
    if (!host) install_guest_screens();
    install_record_header();
    install_armor_looks();
    install_creator();
    install_party();
    if (host) {
        install_bodies();
        install_spawners();
        install_paperdoll_bodies();
        install_server_stop_watch();
        install_no_pause();
    }
    if (host)
        log_line("host mode: the campaign server will also answer on UDP port %d", g_port);
    else
        log_line(g_join_address[0] ? "join mode: will connect to %s once the player passes the title screen"
                                   : "join mode: a server address given with -Client.ServerIp is reached over UDP",
                 g_join_address);
}

}  // namespace anchor

using namespace anchor;

// --- dinput8.dll stand-in: the game only needs DirectInput8Create ---

extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(HINSTANCE instance, DWORD version, REFIID iid, void** out,
                                                                   void* outer) {
    typedef HRESULT(WINAPI * Create)(HINSTANCE, DWORD, REFIID, void**, void*);
    static Create real = nullptr;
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
        setup(self);
    }
    return TRUE;
}
