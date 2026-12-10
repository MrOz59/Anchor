// Anchor: LAN co-op for the campaign, a mod the loader (native/loader) loads as mods\Anchor\Anchor.dll.
//
// The campaign runs a server and a client in one process. They talk through "memory sockets":
// an in-process stand-in for UDP, where a packet is queued under its destination port. This DLL
// gives a memory socket a real UDP socket on the same port number (its "twin"), so that the
// campaign server can be reached from another machine and a client can reach a server on one:
//   - a packet sent to an address that is not this machine's loopback leaves through the twin;
//   - when a memory socket has nothing queued, it receives from its twin.
//
// It changes no game code: it only replaces entries in method tables. It starts when the loader
// loads it (ModLoad), or on another build than the reference one once the game's code runs
// (ModGameRunning): see shared/mod.h and shared/game.h.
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
//   ANCHOR_SCAN=1        on the reference build, look the addresses up by signature anyway (as on any
//                          other build, once the game's code runs) and log whether each is found where
//                          it is: the check of signatures.inc in the game itself
//   ANCHOR_TRACE=n       diagnostics: log the first n packets of each direction as hex; when this
//                          side sends a disconnect, the last packets it received and the call stack;
//                          packets the game cannot read to their end, and which part failed; and
//                          every 10 seconds, datagrams per UDP port and the fate of ghost packets
// Without ANCHOR the mod does nothing.

#include "core.h"
#include "../../shared/mod.h"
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
#include "resolve.h"
#include "rules.h"
#include "saves.h"
#include "secure.h"
#include "screens.h"
#include "travel.h"
#include "ui.h"

namespace anchor {

// The method tables the network hooks change hold the functions the mod expects: the last check
// that the addresses are right before anything is changed.
static bool right_game() {
    void** socket = (void**)kMemorySocketMethods;
    void** client = (void**)kClientNetMethods;
    return (uintptr_t)socket[kDestroySlot] == kMemorySocketDestroy && (uintptr_t)socket[kSendSlot] == kMemorySocketSend &&
           (uintptr_t)socket[kReceiveSlot] == kMemorySocketReceive && (uintptr_t)client[kSetupSlot] == kClientNetSetup &&
           (uintptr_t)client[kLostSlot] == kClientNetLost;
}

static bool g_start_host = false;
static volatile LONG g_waiting = 0;  // 1: start once the game's code runs (its first DirectInput8Create)

static void start(bool host);

// Reads the settings and starts, or waits for the game's code to run. False when it does nothing.
static bool setup() {
    char mode[64] = "";
    GetEnvironmentVariableA("ANCHOR", mode, sizeof mode);
    if (!mode[0]) return false;
    InitializeCriticalSection(&g_lock);
    bool host = strncmp(mode, "host", 4) == 0 && (mode[4] == 0 || mode[4] == ':');
    open_log(g_self, host);
    char trace[16] = "";
    if (GetEnvironmentVariableA("ANCHOR_TRACE", trace, sizeof trace)) g_trace = atoi(trace);
    if (!host && strncmp(mode, "join:", 5) == 0 && strlen(mode + 5) < sizeof g_join_address) strcpy(g_join_address, mode + 5);
    if (!host && strcmp(mode, "join") != 0 && !g_join_address[0]) {
        log_line("unknown ANCHOR mode '%s': doing nothing", mode);
        return false;
    }
    if (host && mode[4] == ':') g_port = atoi(mode + 5);
    if (g_port < 1 || g_port > 65535) {
        log_line("bad port in ANCHOR='%s': doing nothing", mode);
        return false;
    }
    bool reference = false;
    if (!measure_game(&reference)) {
        log_line("the game is not loaded where it always is: doing nothing");
        return false;
    }
    char scan[8] = "";
    bool scan_anyway = GetEnvironmentVariableA("ANCHOR_SCAN", scan, sizeof scan) && scan[0] == '1';
    if (!reference || scan_anyway) {
        // Another build's code is only decrypted once it runs, so the addresses are looked up then.
        log_line(reference ? "ANCHOR_SCAN: the addresses will be looked up by signature once the game's code runs"
                           : "not the build the mod was mapped on (patch 11, build 922724): its addresses will be "
                             "looked up by signature once the game's code runs");
        g_start_host = host;
        InterlockedExchange(&g_waiting, 1);
        return true;
    }
    start(host);
    return true;
}

static void start(bool host) {
    if (!right_game()) {
        log_line("the game's method tables are not what the mod expects: doing nothing");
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

// --- What the loader calls (shared/mod.h) ---

MOD_EXPORT int ModLoad(const ModLoader*) {
    return setup() ? 1 : 0;
}

MOD_EXPORT void ModGameRunning() {
    if (!InterlockedExchange(&g_waiting, 0)) return;
    bool reference = false;
    if (measure_game(&reference) && resolve_game_addresses(reference)) start(g_start_host);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        g_self = self;
    }
    return TRUE;
}
