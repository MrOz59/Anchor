// Co-op rules on the server: conversations belong to the host, no pause, no leash for guests,
// level events fire once.

#include "rules.h"
#include "log.h"
#include "net.h"
#include "party.h"

namespace anchor {

// Diagnostics (ANCHOR_TRACE): the events of the entities that run conversations, on each side.
struct WatchedEntity {
    const char* name;
    uintptr_t table;
    uintptr_t original;
};
static WatchedEntity g_conversation_hooks[] = {
    {"server conversation", 0x141DE28B0, 0x1431BE268},
    {"client conversation", 0x141DE0BA0, 0x1431AD64A},
    {"conversation controller", 0x141DE1510, 0x1431AD6AD},
    {"conversation timeline", 0x141DE2630, 0x143E2B845},
};
static int g_conversation_logged = 0;

// Conversations. One is started on the server; the server's conversation entity then sends its
// messages (start playing, lines, the choices, stop) to every client, each addressed to that client's
// copy of the entity, and every client plays it: the cinematic, the subtitles, the wheel of choices. In
// single player there is one client. In the campaign a conversation is the Inquisitor's: she speaks the
// player's lines. So in co-op it belongs to the player who has the campaign, the host: a guest's game
// drops the conversation's messages and goes on playing, and the server takes choices and skips only
// from the host.
const uintptr_t kClientConversationEntry = 0x141DE6680;  // listener of the conversation's messages on a client
const uintptr_t kClientConversationHandler = 0x1431CB72B;  // (listener, message)
const uintptr_t kServerConversationEntry = 0x141DE6670;  // listener of the clients' messages on the server
const uintptr_t kServerConversationHandler = 0x1431CB936;
const uint32_t kConversationCategory = 0x116D27A8;
typedef uintptr_t (*MessageHandlerFn)(void* self, void* message);
static MessageHandlerFn g_client_conversation = nullptr;
static MessageHandlerFn g_server_conversation = nullptr;
static int g_conversation_drops = 0;

static uintptr_t client_conversation_hook(void* self, void* message) {
    if (!g_host && g_joined) {
        if (g_conversation_drops++ < 40)
            log_line("a conversation message %08x is not played here: the conversation is the host's", field<uint32_t>(message, 0xC));
        return 0;
    }
    return g_client_conversation(self, message);
}

static uintptr_t server_conversation_hook(void* self, void* message) {
    void* connection = field<void*>(message, 0x28);
    void* player = connection ? connection_player(connection) : nullptr;
    if (player && is_guest_player(player)) {
        if (g_conversation_drops++ < 40)
            log_line("a guest's conversation message %08x is ignored: the conversation is the host's", field<uint32_t>(message, 0xC));
        return 0;
    }
    return g_server_conversation(self, message);
}

template <int N>
uintptr_t watched_event_hook(void* entity, void* event) {
    if (g_conversation_logged < 600) {
        g_conversation_logged++;
        log_line("%s %p event %08x (thread %lu)", g_conversation_hooks[N].name, entity, field<uint32_t>(event, 8), GetCurrentThreadId());
    }
    return ((uintptr_t (*)(void*, void*))g_conversation_hooks[N].original)(entity, event);
}

static void watch_conversations() {
    void* hooks[] = {(void*)watched_event_hook<0>, (void*)watched_event_hook<1>, (void*)watched_event_hook<2>, (void*)watched_event_hook<3>};
    for (int i = 0; i < 4; i++)
        if ((uintptr_t)((void**)g_conversation_hooks[i].table)[5] != g_conversation_hooks[i].original || !replace_method(g_conversation_hooks[i].table, 5, hooks[i]))
            log_line("cannot watch the %s entities", g_conversation_hooks[i].name);
}

// Setup: conversations belong to the host.
void install_conversations() {
    if (g_trace) watch_conversations();
    g_client_conversation = (MessageHandlerFn)kClientConversationHandler;
    g_server_conversation = (MessageHandlerFn)kServerConversationHandler;
    if (*(uintptr_t*)kClientConversationEntry != kClientConversationHandler ||
        *(uintptr_t*)kServerConversationEntry != kServerConversationHandler ||
        !replace_method(kClientConversationEntry, 0, (void*)client_conversation_hook) ||
        !replace_method(kServerConversationEntry, 0, (void*)server_conversation_hook))
        log_line("cannot watch the conversations: every player will be put in each one");
}

// No pause in co-op. A client's menus (and a few other things) ask the server, through its time
// manager's listener, to scale time down to 0 for the whole game. In single player that pauses the
// world; with guests it would stop everyone, so while a guest plays the server leaves the time alone:
// the world goes on for every player, and only the screen of whoever opened the menu stops.
const uintptr_t kTimeListenerEntry = 0x141FADDC0;  // the server time manager's message listener: entry of its table
const uintptr_t kTimeListener = 0x143B5977E;       // (time manager + 0xC0, message)
const uint32_t kTimeScaleRequest = 0xC993FB6D;     // from a client: +0x40 id, +0x44 layer, +0x48 scale
static PartyHandlerFn g_time_listener = nullptr;
static int g_time_requests_logged = 0;

bool guests_playing() {
    for (int i = 0; i < g_guest_count; i++)
        if (g_guests[i].stage != kReturned && g_guests[i].stage != kGaveUp) return true;
    return false;
}

static uintptr_t time_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 0xC) == kTimeScaleRequest) {
        float scale = field<float>(message, 0x48);
        bool ignore = scale < 0.99f && guests_playing();
        if (g_time_requests_logged++ < 50)
            log_line("a client asks for time scale %.2f (id %08x, layer %d)%s", scale, field<uint32_t>(message, 0x40),
                     field<int>(message, 0x44), ignore ? ": ignored, a guest is playing" : "");
        if (ignore) return 0;
    }
    return g_time_listener(self, message);
}

// Setup, on the host.
void install_no_pause() {
    g_time_listener = (PartyHandlerFn)kTimeListener;
    if (*(uintptr_t*)kTimeListenerEntry != kTimeListener || !replace_method(kTimeListenerEntry, 0, (void*)time_listener_hook))
        log_line("cannot watch the time manager: a menu opened by any player will pause everyone");
}

// No leash on guests. The level's party logic keeps the party together: a distance check (a
// DistanceEventEntity) fires when a member gets some 20 to 30 m from the leader, and a teleport entity
// (ServerTeleportEntity) then puts that member next to the leader. For companions the AI drives that is
// how they catch up; in single player the human always is the leader. A guest is no follower: while a
// teleport entity acts on a distance check's event, a character that a guest drives is not moved.
const uintptr_t kDistanceEventMethods = 0x141DAEF20;   // DistanceEventEntity
const uintptr_t kDistanceEvent = 0x1430CDD03;          // entry 5: (entity, event)
const uintptr_t kTeleportEntityMethods = 0x141FB7000;  // ServerTeleportEntity
const uintptr_t kTeleportEntityEvent = 0x143B89BCE;    // entry 5: (entity, event)
const uintptr_t kServerCreatureMethods = 0x141E27CF0;
const int kCreatureTeleportSlot = 100;
const uintptr_t kCreatureTeleport = 0x143315783;  // (creature, transform, flag)
typedef void* (*CreatureTeleportFn)(void* creature, void* transform, bool flag);
static CreatureTeleportFn g_creature_teleport = nullptr;
static EntityEventFn2 g_distance_event = nullptr;
static EntityEventFn2 g_teleport_entity_event = nullptr;
static DWORD g_distance_thread = 0;  // the thread inside a distance check's event, and how deep
static int g_distance_depth = 0;
static int g_leash_depth = 0;        // inside a teleport entity's event that a distance check caused
static int g_teleports_logged = 0;

static uintptr_t distance_event_hook(void* entity, void* event) {
    DWORD thread = GetCurrentThreadId();
    bool server = g_guest_count > 0 && (g_distance_depth == 0 || g_distance_thread == thread);
    if (!server) return g_distance_event(entity, event);
    g_distance_thread = thread;
    g_distance_depth++;
    uintptr_t result = g_distance_event(entity, event);
    g_distance_depth--;
    return result;
}

static uintptr_t teleport_entity_event_hook(void* entity, void* event) {
    bool leash = g_distance_depth > 0 && g_distance_thread == GetCurrentThreadId();
    if (leash) g_leash_depth++;
    uintptr_t result = g_teleport_entity_event(entity, event);
    if (leash) g_leash_depth--;
    return result;
}

// Host: a guest's own character is made where the level's spawner for its slot stands, which can be
// far from the party, and once it was seen falling through the ground (made before the ground there
// was solid). A second after the guest gets it, it is put next to the host's character; and a guest's
// character that ends up far below the host's (falling) is put back there.
const int kServerPosition = 0x680;  // server creature: x, y, z
const float kFallen = 150.0f;       // metres below the host's character

static void put_beside(void* creature, const float* at, float side) {
    alignas(16) float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, at[0] + side, at[1] + 0.3f, at[2], 1};
    CreatureTeleportFn teleport = g_creature_teleport ? g_creature_teleport : (CreatureTeleportFn)kCreatureTeleport;
    teleport(creature, transform, true);
}

void place_guests() {
    void* players = server_globals() ? field<void*>(server_globals(), 0x60) : nullptr;
    void* host = players ? ((void* (*)(void*))kFirstHuman)(players) : nullptr;
    void* leader = host ? field<void*>(host, kPlayerCharacter) : nullptr;
    if (!leader) return;
    float there[3];
    memcpy(there, &field<float>(leader, kServerPosition), sizeof there);
    if (!(there[1] > -1e6f && there[1] < 1e6f)) return;
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.stage != kDone) continue;
        void* character = slot_character(guest.slot);
        if (!character || character == leader || field<void*>(character, kCharacterPlayer) != guest.player) continue;
        float y = field<float>(character, kServerPosition + 4);
        bool fallen = !(y > there[1] - kFallen);
        bool fresh = guest.body >= 0 && !guest.placed && now > guest.playing_since + 1000;
        if (!fallen && !fresh) continue;
        guest.placed = true;
        put_beside(character, there, 1.5f + 1.0f * i);
        log_line("guest player %p's character was %s: put next to the host's", guest.player,
                 fallen ? "falling, far below the host's character" : "made away from the party");
    }
}

static void* creature_teleport_hook(void* creature, void* transform, bool flag) {
    void* driver = field<void*>(creature, kCharacterPlayer);
    bool human = driver && !field<uint8_t>(driver, kPlayerIsAi);
    bool leash = g_leash_depth > 0 && g_distance_thread == GetCurrentThreadId();
    if (human && leash && is_guest_player(driver)) {
        if (g_teleports_logged++ < 5) log_line("a guest's character strayed from the leader: left where it is");
        return nullptr;
    }
    if (g_trace && human && g_teleports_logged++ < 12) {
        const float* to = (const float*)transform + 12;
        log_line("a human's character %p is teleported to (%.1f, %.1f, %.1f), flag %d; stack:", creature, to[0], to[1], to[2], (int)flag);
        log_stack();
    }
    return g_creature_teleport(creature, transform, flag);
}

// Setup, on the host.
void install_no_leash() {
    g_creature_teleport = (CreatureTeleportFn)kCreatureTeleport;
    g_distance_event = (EntityEventFn2)kDistanceEvent;
    g_teleport_entity_event = (EntityEventFn2)kTeleportEntityEvent;
    if ((uintptr_t)((void**)kServerCreatureMethods)[kCreatureTeleportSlot] != kCreatureTeleport ||
        (uintptr_t)((void**)kDistanceEventMethods)[5] != kDistanceEvent ||
        (uintptr_t)((void**)kTeleportEntityMethods)[5] != kTeleportEntityEvent ||
        !replace_method(kServerCreatureMethods, kCreatureTeleportSlot, (void*)creature_teleport_hook) ||
        !replace_method(kDistanceEventMethods, 5, (void*)distance_event_hook) ||
        !replace_method(kTeleportEntityMethods, 5, (void*)teleport_entity_event_hook))
        log_line("cannot watch the teleports: a guest that strays from the host is pulled back");
}

// Event syncs (EventSyncEntity): the server sends an event to its clients and fires the entity's output
// when a client says the event reached it (EventSyncReachedClientMessage, category "EventSync": +0x28
// the sender's connection, +0x40 data, +0x48 the entity's ghost reference, +0x58 bus; server listener
// table 0x141FB3AD0, entry 0x143B7F639). It fires once for each client that answers. The campaign's
// content expects one client, so with a guest connected some outputs fired twice: the paperdoll scene's
// "Start" (0x143367E7C) reset the record manager right after it had made the preview character, and
// the host's screen then waited forever for a character that never came. As Kyber filters event syncs
// from clients, the host leaves its guests' answers out: each event fires once, on the host's answer.
const uintptr_t kEventSyncListenerMethods = 0x141FB3AD0, kEventSyncListener = 0x143B7F639;
const uint32_t kEventSyncCategory = 0xF65C75AE, kEventSyncReached = 0x458F8B20;
static PaperdollListenerFn g_event_sync_listener = nullptr;
static int g_event_syncs_dropped = 0;

static uintptr_t event_sync_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 8) == kEventSyncCategory && field<uint32_t>(message, 0xC) == kEventSyncReached) {
        void* from = field<void*>(message, 0x28);
        if (from && live_connection(from) && find_guest(connection_player(from))) {
            if (g_event_syncs_dropped++ < 40)
                log_line("an event sync a guest reached is left to the host's own (data %08x, bus %08x)", field<uint32_t>(message, 0x40),
                         field<uint32_t>(message, 0x58));
            return 0;
        }
    }
    return g_event_sync_listener(self, message);
}

// Setup, on the host.
void install_event_syncs() {
    g_event_sync_listener = (PaperdollListenerFn)kEventSyncListener;
    if (((uintptr_t*)kEventSyncListenerMethods)[0] != kEventSyncListener ||
        !replace_method(kEventSyncListenerMethods, 0, (void*)event_sync_listener_hook))
        log_line("cannot watch the event syncs: with a guest, some of the campaign's events fire twice");
}

}  // namespace anchor
