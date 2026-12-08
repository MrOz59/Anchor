// The Character Record and Inventory screens with more than one player: requests and answers
// between the players' games.

#include "screens.h"
#include "log.h"
#include "paperdoll.h"
#include "party.h"
#include "side_channel.h"
#include "ui.h"

namespace anchor {

// These screens show a paperdoll: the client sends the server's paperdoll managers (one per screen
// type, listener entries 0x141E46170 and 0x141E49F70) a request (PaperdollSpawnPaperdollMessage
// 38E42778/A459F355, then PaperdollInternalNext/Select 2BA593DF/582EA893, B80112FC, and acks 09F78184;
// +0x28 = the sender's connection, +0x40 = screen type, +0x44 = member id or step), and the managers
// answer with PaperdollInternalReadyToDisplay (09B03F9E), PaperdollInternalCharacterChanged (4F01F0EF),
// PaperdollPreCharacterChanged (1AA1DF0F) and PaperdollChangeRejected, which the server sends to every
// client (0x143B69BDE: per connection it asks the message's method +0x10 where it goes, 2 = not to
// clients). Each manager keeps one screen's state, and the game has a single player in mind:
// - every other client took the answers as its own (the host's camera moved to the paperdoll scene
//   when a guest opened its inventory): the host's DLL sends ReadyToDisplay, CharacterChanged and
//   ChangeRejected only to the connection that made the last request (PreCharacterChanged still goes
//   to everyone: the paperdoll's creatures are only made once every client has it);
// - two screens open at once made the managers mix the two players' creatures, and the host's game
//   crashed when the second one closed: a request from a player while another player's screen is
//   open waits (that player's screen shows the loading ring) until that screen closes. A screen is
//   open from its request until its game's HUD shows again (the host's own; a guest's game tells the
//   host every second, side kind kScreenState).
const uintptr_t kPaperdollListenerEntries[] = {0x141E46170, 0x141E49F70, 0x141E908C0, 0x141E83CB8};
const char* const kPaperdollListenerNames[] = {"server record manager", "server paperdoll manager", "client paperdoll (internal)",
                                               "client paperdoll"};
const uint32_t kPaperdollSpawn = 0xA459F355, kPaperdollNext = 0x582EA893, kPaperdollSelect = 0xB80112FC, kPaperdollAck = 0x09F78184;
const uintptr_t kPaperdollSpawnMethods = 0x141EA6E90;
// The answers' method +0x10 (0x144EA9757: 1 = from the server to clients) in each one's table.
const uintptr_t kPaperdollAnswerTables[] = {0x141EA70F0, 0x141EA70A0, 0x141EA6FA0, 0x141EA6F50};
const uintptr_t kToClients = 0x144EA9757;
const uintptr_t kBroadcastAsks[] = {0x143B69C4C, 0x143B69C5A};  // return addresses in the server's send-to-all loop
const uintptr_t kResolveGhost = 0x143C6CC2A;     // (ghost reference): the entity + 0x80, or null
const uintptr_t kAskPaperdollMember = 0x1434D3E50;  // client: (paperdoll manager, member id) asks the server to show that member
PaperdollListenerFn g_paperdoll_listeners[4];
static bool g_guest_requests_logged = false;
static void* g_paperdoll_owner = nullptr;  // server: the connection whose screen the managers answer
static void* g_paperdoll_selves[2][8];     // server: the listeners that get the requests
static int g_paperdoll_self_counts[2] = {};

// Server: whose screen is open.
struct OpenScreen {
    void* connection;
    ULONGLONG since;
};
static OpenScreen g_open_screens[8];
static int g_open_screen_count = 0;
static void* g_host_connection = nullptr;  // the host's own game's connection, once it asked for a screen
struct WaitingScreen {
    void* connection;
    int32_t type, member;
    void* extra;
    bool set;
};
static WaitingScreen g_waiting_screen = {};

static bool screen_open_for_other(void* connection) {
    for (int i = 0; i < g_open_screen_count; i++)
        if (g_open_screens[i].connection != connection && live_connection(g_open_screens[i].connection)) return true;
    return false;
}

static void mark_screen_open(void* connection) {
    for (int i = 0; i < g_open_screen_count; i++)
        if (g_open_screens[i].connection == connection) {
            g_open_screens[i].since = GetTickCount64();
            return;
        }
    if (g_open_screen_count < 8) g_open_screens[g_open_screen_count++] = {connection, GetTickCount64()};
}

template <int N>
uintptr_t paperdoll_listener_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    if (g_trace)
        log_line("paperdoll: %s %p gets %08x/%08x +28 %p +40 %d +44 %d +48 %p +58 %d", kPaperdollListenerNames[N], self, category,
                 type, field<void*>(message, 0x28), field<int32_t>(message, 0x40), field<int32_t>(message, 0x44),
                 field<void*>(message, 0x48), field<int32_t>(message, 0x58));
    if (N >= 2 || g_paperdoll_native) return g_paperdoll_listeners[N](self, message);
    // A guest's game makes its own screen with its own character (see answer_my_screen): the server
    // makes paperdolls for the host's screens only.
    // (Only these messages carry the sender's connection at +0x28: the listeners also get others.)
    void* from = field<void*>(message, 0x28);
    bool request = (field<uint32_t>(message, 8) == kPaperdollCategory && field<uint32_t>(message, 0xC) == kPaperdollSpawn) ||
                   field<uint32_t>(message, 8) == kPaperdollInternal;
    if (request && from && live_connection(from) && find_guest(connection_player(from))) {
        if (!g_guest_requests_logged) log_line("paperdoll screens: a guest's request is left to its own game (connection %p)", from);
        g_guest_requests_logged = true;
        return 0;
    }
    bool known = false;
    for (int i = 0; i < g_paperdoll_self_counts[N] && !known; i++) known = g_paperdoll_selves[N][i] == self;
    if (!known && g_paperdoll_self_counts[N] < 8) g_paperdoll_selves[N][g_paperdoll_self_counts[N]++] = self;
    void* sender = field<void*>(message, 0x28);
    bool spawn = category == kPaperdollCategory && type == kPaperdollSpawn;
    bool step = category == kPaperdollInternal && (type == kPaperdollNext || type == kPaperdollSelect || type == kPaperdollAck);
    if (sender && (spawn || step) && screen_open_for_other(sender)) {
        // Another player's screen is open: this one waits (each listener gets the same request).
        if (spawn && !(g_waiting_screen.set && g_waiting_screen.connection == sender)) {
            g_waiting_screen = {sender, field<int32_t>(message, 0x40), field<int32_t>(message, 0x44), field<void*>(message, 0x48), true};
            log_line("paperdoll screens: connection %p asks for a screen (type %d) while another player's is open: it waits",
                     sender, g_waiting_screen.type);
        }
        return 0;
    }
    if (sender && spawn) {
        mark_screen_open(sender);
        if (!g_host_connection && !find_guest(connection_player(sender))) g_host_connection = sender;
    }
    if (sender && (spawn || (step && type != kPaperdollAck)) && sender != g_paperdoll_owner) {
        g_paperdoll_owner = sender;
        log_line("paperdoll screens: the server answers only connection %p now (screen type %d)", sender, field<int32_t>(message, 0x40));
    }
    return g_paperdoll_listeners[N](self, message);
}

// Server, every update: screens whose game shows its HUD again are closed; then a waiting request goes in.
void paperdoll_screens_update() {
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_open_screen_count; i++) {
        OpenScreen& screen = g_open_screens[i];
        bool closed = !live_connection(screen.connection);
        if (!closed && screen.connection == g_host_connection) {
            closed = g_hud_visible && now > screen.since + 500;
        } else if (!closed) {
            const sockaddr_in* peer = (const sockaddr_in*)((char*)screen.connection + kConnectionPeer);
            EnterCriticalSection(&g_lock);
            for (int k = 0; peer && k < g_peer_hud_count; k++)
                if (g_peer_huds[k].peer.sin_addr.s_addr == peer->sin_addr.s_addr && g_peer_huds[k].peer.sin_port == peer->sin_port)
                    closed = g_peer_huds[k].visible && g_peer_huds[k].at > screen.since + 1500;
            LeaveCriticalSection(&g_lock);
        }
        if (closed) g_open_screens[i--] = g_open_screens[--g_open_screen_count];
    }
    if (!g_waiting_screen.set) return;
    if (!live_connection(g_waiting_screen.connection)) {
        g_waiting_screen.set = false;
        return;
    }
    if (screen_open_for_other(g_waiting_screen.connection)) return;
    WaitingScreen waiting = g_waiting_screen;
    g_waiting_screen.set = false;
    alignas(16) uint8_t message[0x80] = {};
    field<uintptr_t>(message, 0) = kPaperdollSpawnMethods;
    field<uint32_t>(message, 8) = kPaperdollCategory;
    field<uint32_t>(message, 0xC) = kPaperdollSpawn;
    field<void*>(message, 0x28) = waiting.connection;
    field<int32_t>(message, 0x40) = waiting.type;
    field<int32_t>(message, 0x44) = waiting.member;
    field<void*>(message, 0x48) = waiting.extra;
    log_line("paperdoll screens: the other screen closed: connection %p gets its screen (type %d)", waiting.connection, waiting.type);
    for (int i = 0; i < g_paperdoll_self_counts[0]; i++) paperdoll_listener_hook<0>(g_paperdoll_selves[0][i], message);
    for (int i = 0; i < g_paperdoll_self_counts[1]; i++) paperdoll_listener_hook<1>(g_paperdoll_selves[1][i], message);
}

// Where a paperdoll answer goes. Reached through paperdoll_answer_thunk, which passes the caller's rdi:
// in the send-to-all loop, the connection being asked about.
extern "C" uint32_t paperdoll_answer_hook(void* message, void* connection, void* back) {
    if (g_paperdoll_native) return 1;
    bool asked = back == (void*)kBroadcastAsks[0] || back == (void*)kBroadcastAsks[1];
    uint32_t where = asked && g_paperdoll_owner && connection != g_paperdoll_owner ? 2 : 1;
    if (g_trace && asked)
        log_line("paperdoll answer %08x/%08x to %p (owner %p): %s", field<uint32_t>(message, 8), field<uint32_t>(message, 0xC),
                 connection, g_paperdoll_owner, where == 2 ? "kept back" : "sent");
    return where;
}
asm(".globl paperdoll_answer_thunk\n"
    "paperdoll_answer_thunk:\n"
    "    mov %rdi, %rdx\n"
    "    mov (%rsp), %r8\n"
    "    jmp paperdoll_answer_hook\n");
extern "C" void paperdoll_answer_thunk();

// Guest: the server says the screen is ready, or which member it shows, as soon as the host's game has
// the shown paperdoll creature; when the guest's game does not have it yet, the reference in the
// answer (ReadyToDisplay +0x58, CharacterChanged +0x48) is empty and the screen waits forever. The
// guest's DLL then asks again for the same member (as the screen's arrows do) a moment later, until the
// creature is there. ReadyToDisplay carries the members' ids (+0x48, count at -4) and the shown one's
// place (+0x50); CharacterChanged the shown place (+0x44).
struct Reselect {
    char* manager;
    int member;
    ULONGLONG due;
    int tries;
};
static Reselect g_reselect = {};
static int g_paperdoll_members[16];
static int g_paperdoll_member_count = 0;

static uintptr_t client_paperdoll_hook(void* self, void* message) {
    if (g_trace) paperdoll_listener_hook<2>(self, message);
    else g_paperdoll_listeners[2](self, message);
    uint32_t type = field<uint32_t>(message, 0xC);
    if (field<uint32_t>(message, 8) != kPaperdollInternal || (type != kPaperdollReady && type != kPaperdollChanged)) return 0;
    char* manager = (char*)self - 0xC8;
    note_client_paperdoll(manager);
    if (g_host) return 0;
    int screen = ((int (*)(void*))(*(void***)manager)[0xC8 / 8])(manager);
    if (screen != field<int32_t>(message, 0x40)) return 0;
    int place;
    if (type == kPaperdollReady) {
        int* members = field<int*>(message, 0x48);
        uint32_t count = members ? (uint32_t)members[-1] : 0;
        g_paperdoll_member_count = count < 16 ? (int)count : 16;
        for (int i = 0; i < g_paperdoll_member_count; i++) g_paperdoll_members[i] = members[i];
        place = field<int32_t>(message, 0x50);
    } else {
        place = field<int32_t>(message, 0x44);
    }
    void* shown = ((void* (*)(void*))kResolveGhost)((char*)message + (type == kPaperdollReady ? 0x58 : 0x48));
    if (shown) {
        if (g_reselect.manager == manager) g_reselect = {};
        return 0;
    }
    int member = place >= 0 && place < g_paperdoll_member_count ? g_paperdoll_members[place] : -1;
    if (member < 0) return 0;
    int tries = g_reselect.manager == manager && g_reselect.member == member ? g_reselect.tries : 0;
    if (tries >= 12) {
        log_line("paperdoll: the shown creature never came (member %d)", member);
        g_reselect = {};
        return 0;
    }
    g_reselect = {manager, member, GetTickCount64() + 600, tries};
    return 0;
}

// Guest, from the party HUD's update (the client's thread).
void reselect_paperdoll() {
    if (!g_reselect.manager || GetTickCount64() < g_reselect.due) return;
    if (g_hud_visible) {  // the screen was closed
        g_reselect = {};
        return;
    }
    Reselect again = g_reselect;
    g_reselect.manager = nullptr;
    g_reselect.tries = again.tries + 1;
    log_line("paperdoll: the shown creature (member %d) was not here yet: asked for it again (%d)", again.member, again.tries + 1);
    ((void (*)(void*, int))kAskPaperdollMember)(again.manager, again.member);
    g_reselect.manager = again.manager;
    g_reselect.member = again.member;
    g_reselect.due = ~0ULL;  // until the answer comes
}

// Setup: the screens' requests and answers between the players' games.
void install_paperdoll_screens() {
    void* hooks[4] = {(void*)paperdoll_listener_hook<0>, (void*)paperdoll_listener_hook<1>, (void*)client_paperdoll_hook,
                      (void*)paperdoll_listener_hook<3>};
    for (int i = 0; i < 4; i++) {
        bool wanted = i < 2 ? g_host : i == 2 ? true : g_trace;
        if (!wanted) continue;
        g_paperdoll_listeners[i] = (PaperdollListenerFn)kPaperdollListeners[i];
        if (*(uintptr_t*)kPaperdollListenerEntries[i] != kPaperdollListeners[i] ||
            !replace_method(kPaperdollListenerEntries[i], 0, hooks[i]))
            log_line("cannot watch the %s: a guest's Character Record or Inventory may not work", kPaperdollListenerNames[i]);
    }
    for (int i = 0; g_host && i < 4; i++)
        if (((uintptr_t*)kPaperdollAnswerTables[i])[2] != kToClients ||
            !replace_method(kPaperdollAnswerTables[i], 2, (void*)paperdoll_answer_thunk))
            log_line("cannot steer the paperdoll answers (table %llx): the other players' screens will follow each one's",
                     (unsigned long long)kPaperdollAnswerTables[i]);
}

// Diagnostics (ANCHOR_TRACE): the character edits that reach the server (each creature's tactical
// brain listens, entry 0x141ED7038; behaviors D0B40D1F, ability usage D53D75AD, reset 8A3AAC28; +0x40
// ghost reference of the target creature).
typedef uintptr_t (*BrainListenerFn)(void* self, void* message);
const uintptr_t kBrainListenerEntry = 0x141ED7038, kBrainListener = 0x143651CF2;
static BrainListenerFn g_brain_listener = nullptr;

static uintptr_t brain_listener_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    if (type == 0xD0B40D1F || type == 0xD53D75AD || type == 0x8A3AAC28)
        log_line("character edit %08x from connection %p for brain %p (its creature %p): +40 %p +50 %08x +60 %d", type,
                 field<void*>(message, 0x28), self, field<void*>((char*)self - 0x40, 0), field<void*>(message, 0x40),
                 field<uint32_t>(message, 0x50), field<int32_t>(message, 0x60));
    return g_brain_listener(self, message);
}

// Setup, on the host with ANCHOR_TRACE.
void install_brain_trace() {
    g_brain_listener = (BrainListenerFn)kBrainListener;
    if (*(uintptr_t*)kBrainListenerEntry != kBrainListener || !replace_method(kBrainListenerEntry, 0, (void*)brain_listener_hook))
        log_line("diagnostics: cannot watch the character edits");
}

// A blueprint entity's network state (ServerBlueprintEntity, method at 0x141FB2E30 / 0x141FB3E20 =
// 0x143B7B9BB(self, ?, stream, flags)) is written from the pointer just before the entity ([self - 8],
// then +0x18 → +0x40). For the level's blueprint entity that the paperdoll screens use it is empty, and a
// single-player game never sends it; with a guest that used the Inventory, the host's game crashed there
// once the host's own screen closed (twice, reading +0x18 of null). The state is then written as if
// that pointer led to an empty record.
typedef void (*BlueprintStateWriteFn)(void* self, void* other, void* stream, uint32_t flags);
const uintptr_t kBlueprintStateWriteEntries[2] = {0x141FB2E30, 0x141FB3E20};
const uintptr_t kBlueprintStateWrite = 0x143B7B9BB;
static BlueprintStateWriteFn g_blueprint_state_write = nullptr;
alignas(16) static uint8_t g_empty_blueprint_record[0x80] = {};
static void* g_empty_blueprint_owner[4] = {nullptr, nullptr, nullptr, g_empty_blueprint_record};
static bool g_empty_blueprint_logged = false;

static void blueprint_state_write_hook(void* self, void* other, void* stream, uint32_t flags) {
    void** before = (void**)((char*)self - 8);
    if (!flags || *before) return g_blueprint_state_write(self, other, stream, flags);
    if (!g_empty_blueprint_logged) {
        g_empty_blueprint_logged = true;
        log_line("a blueprint entity (%p) without its record is sent to a client: sent as empty", self);
    }
    *before = g_empty_blueprint_owner;
    g_blueprint_state_write(self, other, stream, flags);
    *before = nullptr;
}

// Setup, on the host.
void install_blueprint_guard() {
    g_blueprint_state_write = (BlueprintStateWriteFn)kBlueprintStateWrite;
    for (uintptr_t entry : kBlueprintStateWriteEntries)
        if (*(uintptr_t*)entry != kBlueprintStateWrite || !replace_method(entry, 0, (void*)blueprint_state_write_hook))
            log_line("cannot guard the blueprint entities' network state (%llx): a guest's Inventory may crash the host",
                     (unsigned long long)entry);
}

}  // namespace anchor
