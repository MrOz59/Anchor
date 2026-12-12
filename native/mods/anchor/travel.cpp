// Region changes: the host's server stops, and a guest follows the host to its next level.

#include "travel.h"
#include "bodies.h"
#include "characters.h"
#include "join.h"
#include "log.h"
#include "net.h"

namespace anchor {

static LostFn g_lost = nullptr;

// Guest: a host that travels to another region shuts its server down ("Server shutdown") and starts
// one for the new level. The game would go back to the main menu with "You have lost your connection
// to the session"; instead the guest's game stays where it is, asks the host until it plays the new
// level, and connects to it from there, which loads the level as a join does (see ask_host). Should
// that not happen within a minute and a half, the game goes back to the main menu and asks from there
// (see ui_state_changed_hook).
bool g_follow_host = false;       // ask the host again once back in the main menu
bool g_follow_in_level = false;   // asking the host again without leaving the level
bool g_following = false;         // from the host's "Server shutdown" until this game plays again
ULONGLONG g_follow_since = 0;

static void lost_hook(void* self, int reason, const Text* text) {
    int length = text && text->begin && text->end > text->begin ? (int)(text->end - text->begin) : 0;
    EnterCriticalSection(&g_lock);
    log_line("the client's connection ended: reason %d, text '%.*s'", reason, length < 400 ? length : 400,
             length ? text->begin : "");
    bool shutdown = length == 15 && memcmp(text->begin, "Server shutdown", 15) == 0;
    if (!g_host && g_join_address[0] && (shutdown || g_following)) {
        g_worn = {};
        if (!g_following) g_follow_since = GetTickCount64();
        g_following = true;
        g_follow_in_level = true;
        log_line(shutdown ? "the host closed its level (a change of region?): this game waits for its next level and follows it"
                          : "the connection ended while following the host: this game asks it again");
        LeaveCriticalSection(&g_lock);
        start_asking_host(1.0f);
        return;  // no "lost connection" and no main menu
    }
    if (g_trace) {
        log_line("  possible return addresses on the stack, innermost first:");
        log_stack();
    }
    LeaveCriticalSection(&g_lock);
    g_lost(self, reason, text);
}

// Setup: the client connection's report that it ended (see lost_hook). False when the table cannot be
// changed.
bool install_follow_host() {
    g_lost = (LostFn)kClientNetLost;
    return replace_method(kClientNetMethods, kLostSlot, (void*)lost_hook) != nullptr;
}

// Host: the campaign's server is stopped when the host changes regions or loads a save (the client's
// level loader stops it and makes a new one). Two methods of the object that holds the server (+0x48)
// do it. From then on the host answers guests that it plays no campaign, until the next level's party
// is up (see party_update_hook), so that a guest that follows does not connect to the old server.
GAME uintptr_t kStopServerEntries[2] = {0x141D5E430, 0x141D5E1D0};
GAME uintptr_t kStopServers[2] = {0x142ED6F58, 0x142ED6FD9};
typedef void (*StopServerFn)(void* self);
static StopServerFn g_stop_servers[2] = {};

template <int N>
void stop_server_hook(void* self) {
    g_server_stopped_at = GetTickCount64();
    g_party_alive_at = 0;
    log_line("the campaign's server stops (a change of level)");
    forget_temporary_bodies();
    if (g_trace) {
        log_line("  stopped by method %d (holder %p, server %p); stack:", N, self, field<void*>(self, 0x48));
        log_stack();
    }
    g_stop_servers[N](self);
}

// Setup, on the host.
void install_server_stop_watch() {
    void* hooks[2] = {(void*)stop_server_hook<0>, (void*)stop_server_hook<1>};
    for (int i = 0; i < 2; i++) {
        g_stop_servers[i] = (StopServerFn)kStopServers[i];
        if (*(uintptr_t*)kStopServerEntries[i] != kStopServers[i] || !replace_method(kStopServerEntries[i], 0, hooks[i]))
            log_line("cannot watch the server's stop method %d: a guest may follow too early when the host changes regions", i);
    }
}

}  // namespace anchor
