// Host: the paperdoll scene of guests' characters (body, face), and diagnostics of the paperdoll
// entities.

#include "paperdoll.h"
#include "bodies.h"
#include "characters.h"
#include "faces.h"
#include "log.h"
#include "party.h"
#include "record_header.h"
#include "ui.h"

namespace anchor {

// Each screen's record manager (server) has a paperdoll scene entity at +0x148, which asks its graph
// for the shown member's paperdoll (0x14336EE24: member id and pool slot into its cells, then the
// Spawn event). The scene's spawners are entities of table 0x141E46370 (the ones that report OnSpawned
// back), each with a graph (+0x20) of its own that picks the member's blueprint with a
// BWPartyMemberBlueprintQueryEntity (method table 0x141E0C170, method 5 = events, D27BC17E = query);
// the party spawners' graphs have queries of their own. The DLL keeps the paperdoll spawners from
// their init (method 14) to their deinit (method 18), to know their graphs. A query
// reads four Int32 properties, PartyMemberID (data +0x24, getter 0x144B1C2A5), ClassID (+0x28,
// 0x144B1BF26), GenderID (+0x30, 0x144B1C0FA) and RaceID (+0x2C, 0x144B1C343), and the party
// interface of the entity's realm (+0x18 bit 0) finds the CharacterBlueprintBundle that matches them;
// the paperdoll is that character's PaperdollCharacter. On a slot that wears a guest's character the
// member id is the companion's, so the host's screens showed the companion's body in the guest's armor.
// The paperdoll graphs' queries for that member are asked, for that moment, as the Inquisitor's with
// the guest's choices, as the party spawner is (see spawner_event_hook): the values the getters point
// at are swapped and put back.

const uintptr_t kBlueprintQueryMethods = 0x141E0C170, kBlueprintQueryEvent = 0x1432C4235;
const uint32_t kBlueprintQueryAsk = 0xD27BC17E;
const uintptr_t kQueryInputs[4] = {0x144B1C2A5, 0x144B1BF26, 0x144B1C0FA, 0x144B1C343};  // member, class, gender, race
const uintptr_t kRecordManagerGlobals[4] = {0x142958DB0, 0x142958DA0, 0x142958D98, 0x142958DA8};
const uintptr_t kPaperdollSpawnerMethods = 0x141E46370, kEntityInit = 0x14397997F, kEntityDeinit = 0x143979AAA;
const int kEntityInitSlot = 14, kEntityDeinitSlot = 18;
typedef uintptr_t (*EntityLifeFn)(void* entity, void* a, void* b, void* c);
static EntityEventFn2 g_blueprint_query_event = nullptr;
static void* g_paperdoll_spawners[32];
static int g_paperdoll_spawner_count = 0;
static int g_paperdoll_queries_logged = 0;

static uintptr_t paperdoll_spawner_init_hook(void* entity, void* a, void* b, void* c) {
    EnterCriticalSection(&g_lock);
    if (g_paperdoll_spawner_count < 32) g_paperdoll_spawners[g_paperdoll_spawner_count++] = entity;
    LeaveCriticalSection(&g_lock);
    return ((EntityLifeFn)kEntityInit)(entity, a, b, c);
}

static uintptr_t paperdoll_spawner_deinit_hook(void* entity, void* a, void* b, void* c) {
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_paperdoll_spawner_count; i++)
        if (g_paperdoll_spawners[i] == entity) {
            g_paperdoll_spawners[i] = g_paperdoll_spawners[--g_paperdoll_spawner_count];
            break;
        }
    LeaveCriticalSection(&g_lock);
    return ((EntityLifeFn)kEntityDeinit)(entity, a, b, c);
}

// Whether an entity is in the graph of one of the screens' paperdoll spawners.
static bool in_paperdoll_graph(void* entity) {
    void* graph = field<void*>(entity, 0x20);
    bool found = false;
    EnterCriticalSection(&g_lock);
    for (int i = 0; graph && i < g_paperdoll_spawner_count && !found; i++) found = field<void*>(g_paperdoll_spawners[i], 0x20) == graph;
    LeaveCriticalSection(&g_lock);
    return found;
}

static int* query_input(void* entity, uintptr_t getter) {
    void* graph = field<void*>(entity, 0x20);
    void* data = field<void*>(entity, 0x28);
    if (!graph || !data) return nullptr;
    alignas(16) uint64_t context[4] = {};
    ((void (*)(void*, void*))kPropertyContext)(graph, context);
    alignas(16) uint64_t property[2] = {};
    void* got = ((void* (*)(void*, void*, void*))getter)(data, property, context);
    return got ? ((int* (*)(void*, void*))kPropertyValue)(got, (void*)kInt32Type) : nullptr;
}

static uintptr_t blueprint_query_hook(void* entity, void* event) {
    if (field<uint32_t>(event, 8) != kBlueprintQueryAsk || !(field<uint32_t>(entity, 0x18) & 1) || !in_paperdoll_graph(entity))
        return g_blueprint_query_event(entity, event);
    int* inputs[4];
    for (int i = 0; i < 4; i++) inputs[i] = query_input(entity, kQueryInputs[i]);
    int index = inputs[0] && inputs[1] && inputs[2] && inputs[3] ? body_of_member(*inputs[0]) : -1;
    if (index < 0) return g_blueprint_query_event(entity, event);
    const CustomCharacter& guest = g_bodies[index].character;
    int saved[4] = {*inputs[0], *inputs[1], *inputs[2], *inputs[3]};
    *inputs[0] = (int)kInquisitorMember;
    *inputs[1] = (int)guest.values[0];
    *inputs[2] = (int)guest.values[3];
    *inputs[3] = (int)guest.values[4];
    uintptr_t result = g_blueprint_query_event(entity, event);
    for (int i = 0; i < 4; i++) *inputs[i] = saved[i];
    if (g_paperdoll_queries_logged++ < 20)
        log_line("paperdoll of party member %d (slot %d): %s's body (class %d, gender %d, race %d)", saved[0], index, guest.name,
                 (int)guest.values[0], (int)guest.values[3], (int)guest.values[4]);
    return result;
}

// Setup, on the host.
void install_paperdoll_bodies() {
    g_blueprint_query_event = (EntityEventFn2)kBlueprintQueryEvent;
    uintptr_t* spawner_methods = (uintptr_t*)kPaperdollSpawnerMethods;
    if (spawner_methods[kEntityInitSlot] != kEntityInit || spawner_methods[kEntityDeinitSlot] != kEntityDeinit ||
        ((uintptr_t*)kBlueprintQueryMethods)[5] != kBlueprintQueryEvent ||
        !replace_method(kPaperdollSpawnerMethods, kEntityInitSlot, (void*)paperdoll_spawner_init_hook) ||
        !replace_method(kPaperdollSpawnerMethods, kEntityDeinitSlot, (void*)paperdoll_spawner_deinit_hook) ||
        !replace_method(kBlueprintQueryMethods, 5, (void*)blueprint_query_hook))
        log_line("cannot watch the paperdolls' blueprint queries: your screens show a guest's character in the companion's body");
}

// Diagnostics (ANCHOR_TRACE, host): the events that reach the paperdoll managers' entity (table
// 0x141E46370, entry 5 = 0x143367F0D): OnSpawned (C2311CDE) with the preview character, OnUnspawned
// (4AFB2385). For each, the busy record manager's pool after the event.
typedef uintptr_t (*PaperdollEventFn)(void* entity, void* event);
const uintptr_t kPaperdollEventMethods = 0x141E46370, kPaperdollEvent = 0x143367F0D;
static PaperdollEventFn g_paperdoll_event = nullptr;

static void log_paperdoll_pools(const char* when) {
    for (uintptr_t global : kRecordManagerGlobals) {
        char* inner = *(char**)global;
        char* manager = inner ? inner - 0x4B0 : nullptr;
        if (!manager || !field<uint8_t>(manager, 0x4A0)) continue;
        char line[400];
        int used = 0;
        for (char* at = field<char*>(manager, 0x2F0); at && at < field<char*>(manager, 0x2F8) && used < 360; at += 0x18) {
            char* entry = field<char*>(at, 0);
            used += snprintf(line + used, sizeof line - used, " [state %d serial %d member %d creature %p]", field<int32_t>(at, 0x10),
                             field<int32_t>(at, 0xC), entry ? field<int32_t>(entry, 0x10) : -1, entry ? field<void*>(entry, 0) : nullptr);
        }
        log_line("  %s: record manager %p pool%s", when, manager, line);
    }
}

// Diagnostics (ANCHOR_TRACE, host): in which step of the party update (or between two) the busy
// record managers' pool changes.
static char g_paperdoll_pool_seen[600] = "";

void watch_paperdoll_step(const char* step) {
    if (!g_trace) return;
    char text[600];
    int used = 0;
    for (uintptr_t global : kRecordManagerGlobals) {
        char* inner = *(char**)global;
        char* manager = inner ? inner - 0x4B0 : nullptr;
        if (!manager || !field<uint8_t>(manager, 0x4A0)) continue;
        used += snprintf(text + used, sizeof text - used, " %p:", manager);
        for (char* at = field<char*>(manager, 0x2F0); at && at < field<char*>(manager, 0x2F8) && used < 540; at += 0x18) {
            char* entry = field<char*>(at, 0);
            used += snprintf(text + used, sizeof text - used, " [%d %d %p]", field<int32_t>(at, 0x10), field<int32_t>(at, 0xC),
                             entry ? field<void*>(entry, 0) : nullptr);
        }
    }
    text[used] = 0;
    if (strcmp(text, g_paperdoll_pool_seen) == 0) return;
    strcpy(g_paperdoll_pool_seen, text);
    log_line("paperdoll pool (state serial creature) changed in %s:%s", step, used ? text : " no screen");
}

static uintptr_t paperdoll_event_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    uintptr_t result = g_paperdoll_event(entity, event);
    log_line("paperdoll entity %p gets event %08x", entity, id);
    log_paperdoll_pools("after it");
    return result;
}

// Diagnostics (ANCHOR_TRACE, host): the paperdoll scene's other entity (table 0x141E45F30, entry 5 =
// 0x143367E7C) starts a record manager on "Start" (0x14336CE03: entity at +0x148, shown = none, entries
// rebuilt from the party, the party leader shown, which sends PaperdollPreCharacterChangedMessage) and
// stops it on "Stop". Logged with the call chain, to see where a second Start comes from.
const uintptr_t kPaperdollStarterMethods = 0x141E45F30, kPaperdollStarter = 0x143367E7C;
static PaperdollEventFn g_paperdoll_starter = nullptr;

static uintptr_t paperdoll_starter_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    log_line("paperdoll scene entity %p gets event %08x", entity, id);
    CONTEXT here = {};
    RtlCaptureContext(&here);
    log_unwound(&here);
    return g_paperdoll_starter(entity, event);
}

// Setup, on the host with ANCHOR_TRACE.
void install_paperdoll_trace() {
    g_paperdoll_starter = (PaperdollEventFn)kPaperdollStarter;
    if (((uintptr_t*)kPaperdollStarterMethods)[5] != kPaperdollStarter ||
        !replace_method(kPaperdollStarterMethods, 5, (void*)paperdoll_starter_hook))
        log_line("diagnostics: cannot watch the paperdoll scene's start");
    g_paperdoll_event = (PaperdollEventFn)kPaperdollEvent;
    if (((uintptr_t*)kPaperdollEventMethods)[5] != kPaperdollEvent || !replace_method(kPaperdollEventMethods, 5, (void*)paperdoll_event_hook))
        log_line("diagnostics: cannot watch the paperdoll entity's events");
}
const int kPaperdollShown = 0xD8, kPaperdollShownMember = 0xE4;
volatile int g_body_members[kBodies] = {-1, -1, -1, -1};
static char* g_client_paperdolls[8];
static int g_client_paperdoll_count = 0;
static void* g_dressed_paperdolls[8];
static int g_dressed_paperdoll_count = 0;

void note_client_paperdoll(char* manager) {
    for (int i = 0; i < g_client_paperdoll_count; i++)
        if (g_client_paperdolls[i] == manager) return;
    if (g_client_paperdoll_count < 8) g_client_paperdolls[g_client_paperdoll_count++] = manager;
}

// Server thread, after the party's update.
void note_body_members() {
    char* manager = (char*)((void* (*)())kPartyManager)();
    for (int i = 0; i < kBodies; i++) {
        char* slot = manager && g_bodies[i].wanted && g_bodies[i].worn ? (char*)((void* (*)(void*, int))kSlotByIndex)(manager, i) : nullptr;
        g_body_members[i] = slot ? field<int>(slot, kSlotId) : -1;
    }
}

static char* paperdoll_shown(char* manager) {
    void** reference = field<void**>(manager, kPaperdollShown);
    return reference && *reference ? (char*)*reference - 8 : nullptr;
}

// The slot whose guest's character a shown paperdoll stands for, or -1.
int paperdoll_body(char* creature) {
    for (int i = 0; g_host && creature && i < g_client_paperdoll_count; i++) {
        if (paperdoll_shown(g_client_paperdolls[i]) != creature) continue;
        int member = field<int>(g_client_paperdolls[i], kPaperdollShownMember);
        for (int k = 0; member >= 0 && k < kBodies; k++)
            if (g_body_members[k] == member) return k;
    }
    return -1;
}

// From the party HUD's update (the client's thread), on the host.
void dress_paperdolls() {
    if (g_hud_visible) {  // no screen open: the next paperdolls are new creatures
        g_dressed_paperdoll_count = 0;
        return;
    }
    for (int i = 0; i < g_client_paperdoll_count; i++) {
        char* shown = paperdoll_shown(g_client_paperdolls[i]);
        int index = is_creature(shown) ? paperdoll_body(shown) : -1;
        if (index < 0 || !g_bodies[index].own) continue;
        bool dressed = false;
        for (int k = 0; k < g_dressed_paperdoll_count && !dressed; k++) dressed = g_dressed_paperdolls[k] == shown;
        if (dressed) continue;
        if (!wear_face(shown, g_bodies[index].own->face, g_bodies[index].head_id)) continue;
        g_dressed_paperdolls[g_dressed_paperdoll_count < 8 ? g_dressed_paperdoll_count++ : 0] = shown;
        log_line("the paperdoll %p shows %s's character (slot %d)", shown, g_bodies[index].character.name, index);
    }
}

}  // namespace anchor
