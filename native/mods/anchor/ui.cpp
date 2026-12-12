// The UI: its messages, the UI graphs (HUD, overlay), the HUD's visibility, the pause, and a
// property trace.

#include "ui.h"
#include "creator.h"
#include "join.h"
#include "log.h"
#include "net.h"
#include "rules.h"

namespace anchor {

// Every message the UI system gets passes here. It starts the join from the menu (see join.cpp) and, for
// diagnostics (ANCHOR_TRACE), logs the first messages of each kind, so that the host's and the
// guest's sequences can be compared.
GAME uintptr_t kUiSystemMethods = 0x141EA8138;  // method table at UI system + 0x20 (the game's own UI class)
GAME uintptr_t kUiSystemHandler = 0x143558D23;  // entry 0: (UI system + 0x20, message); ends in the base's 0x143460B97
static ClientPartyHandlerFn g_ui_handler = nullptr;
struct SeenMessage {
    uint32_t category, type;
    int count;
};
static SeenMessage g_ui_seen[1024];
static int g_ui_seen_count = 0;
const int kUiMessagesLogged = 8;  // of each kind, so that the ones that tick do not flood the log

// The level's UI graph entities (ClientUIGraphEntity) run the UI graphs: the HUD, the PC overlay (Esc and
// the menu keys), the tooltips. The level's logic starts each one with an event named after one of the
// graph's entry nodes, and the HUD graph's nodes are also what enable the game input. A guest never gets
// those events (they come with the save-load flow), so the DLL keeps track of the entities and, once
// the guest plays, sends them the events that start them.
GAME uintptr_t kUiGraphMethods = 0x141F764B0;
const int kUiGraphEventSlot = 5;
GAME uintptr_t kUiGraphEvent = 0x143A16A63;  // (entity, event): event +8 = id, djb2-xor hash of an entry node's name
const int kUiGraphInitSlot = 14;
GAME uintptr_t kUiGraphInit = 0x14397997F;
const int kUiGraphDeinitSlot = 18;
GAME uintptr_t kUiGraphDeinit = 0x143979AAA;
typedef uintptr_t (*EntityFn)(void* entity);
static EntityFn g_ui_graph_init = nullptr;
static EntityFn g_ui_graph_deinit = nullptr;
EntityEventFn g_ui_graph_event = nullptr;
void* g_ui_graphs[256];
int g_ui_graph_count = 0;
static int g_ui_graph_events_logged = 0;

const char* ui_graph_name(void* entity) {
    char* data = field<char*>(entity, 0x28);
    char* graph = data ? field<char*>(data, 0x28) : nullptr;
    const char* name = graph ? field<const char*>(graph, 0x10) : nullptr;
    return name ? name : "";
}

uint32_t event_id(const char* name) {
    uint32_t id = 0x1505;
    for (; *name; name++) id = id * 33 ^ (uint8_t)*name;
    return id;
}

static uintptr_t ui_graph_init_hook(void* entity) {
    EnterCriticalSection(&g_lock);
    if (g_ui_graph_count < (int)(sizeof g_ui_graphs / sizeof *g_ui_graphs)) g_ui_graphs[g_ui_graph_count++] = entity;
    LeaveCriticalSection(&g_lock);
    return g_ui_graph_init(entity);
}

static uintptr_t ui_graph_deinit_hook(void* entity) {
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_ui_graph_count; i++)
        if (g_ui_graphs[i] == entity) {
            g_ui_graphs[i] = g_ui_graphs[--g_ui_graph_count];
            break;
        }
    LeaveCriticalSection(&g_lock);
    return g_ui_graph_deinit(entity);
}

// Whether this game's HUD shows: the HUD graph stops while a full screen (Character Record, Inventory,
// map, menus) is open and starts again when it closes.
const char kHudGraph[] = "UI/Flow/Graph/HUD/HUD_CombinedHUD_Graph";
volatile bool g_hud_visible = true;
volatile bool g_hud_seen = false;  // the HUD's graph was seen running at least once

// Guest: with ANCHOR_GUEST_SCREENS=0 the Character Record and Inventory are not opened (the hero
// screens graph opens them on these events). They are on by default (see answer_my_screen). They were
// off for a while because the host's first screen of a session then often waited forever; the cause
// was event syncs fired twice (see event_sync_listener_hook).
const char kHeroScreensGraph[] = "UI/Flow/Graph/GLO/GLO_HeroScreens_Graph";
const uint32_t kOpenInventory = 0x7546E7CF, kOpenCharacterRecord = 0xA6E30A81;
static bool g_guest_screens_off = false;  // ANCHOR_GUEST_SCREENS=0 turns the guest's own screens off
bool g_screen_answer_off = false;  // diagnostics, ANCHOR_SCREEN_ANSWER=0: the guest's screens get no answer
// Experiment (ANCHOR_PAPERDOLL_NATIVE=1): the DLL leaves the paperdoll screens to the game on both sides
// (no dropped guest requests, no answer routing, no local answers), to see what a server that is not
// made single player (ANCHOR_SPAWN_FLAGS=24=0) does with several players' screens.
bool g_paperdoll_native = false;
static bool g_screens_refused_logged = false;
static ULONGLONG g_screen_refused_at = 0;
const char kHudOverlayGraph[] = "UI/Flow/Graph/HUD/HUD_PC_Overlay";
const uint32_t kOverlayHide = 0x7C85F065;  // "Hide", which comes right after the screen's event

static uintptr_t ui_graph_event_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    if (!g_host && g_guest_screens_off && (id == kOpenInventory || id == kOpenCharacterRecord) &&
        strcmp(ui_graph_name(entity), kHeroScreensGraph) == 0) {
        if (!g_screens_refused_logged) log_line("the Character Record and Inventory are not open to guests yet: the key does nothing");
        g_screens_refused_logged = true;
        g_screen_refused_at = GetTickCount64();
        // The HUD was stopped for the screen just before: it is started again.
        void* hud = nullptr;
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < g_ui_graph_count && !hud; i++)
            if (strcmp(ui_graph_name(g_ui_graphs[i]), kHudGraph) == 0) hud = g_ui_graphs[i];
        LeaveCriticalSection(&g_lock);
        if (hud && !field<uint8_t>(hud, kUiGraphRunning)) {
            alignas(16) uint8_t start[0x40] = {};
            field<uint32_t>(start, 8) = event_id("EnterScreen");
            g_ui_graph_event(hud, start);
            g_hud_visible = field<uint8_t>(hud, kUiGraphRunning) != 0;
            if (g_hud_visible) g_hud_seen = true;
        }
        return 0;
    }
    if (!g_host && id == kOverlayHide && GetTickCount64() < g_screen_refused_at + 300 && strcmp(ui_graph_name(entity), kHudOverlayGraph) == 0)
        return 0;
    int before = field<uint8_t>(entity, kUiGraphRunning);
    uintptr_t result = g_ui_graph_event(entity, event);
    int after = field<uint8_t>(entity, kUiGraphRunning);
    if (before != after && strcmp(ui_graph_name(entity), kHudGraph) == 0) {
        g_hud_visible = after != 0;
        if (after) g_hud_seen = true;
    }
    if (g_trace && g_ui_graph_events_logged < 300) {
        g_ui_graph_events_logged++;
        log_line("UI graph %s (%p) got event %08x: running %d -> %d (thread %lu)", ui_graph_name(entity), entity,
                 field<uint32_t>(event, 8), before, after, GetCurrentThreadId());
    }
    return result;
}

// The events the host's own graphs get when its save loads, in that order.
const uint32_t kUiGraphStart = 0xDE11E65D;  // starts a graph that has no named entry node
struct UiStart {
    const char* graph;
    const char* event;  // entry node; null: kUiGraphStart
};
const UiStart kGuestUiStarts[] = {
    {"UI/Sound/GlobalUISoundMapper", nullptr},
    {"UI/Flow/Graph/HUD/HUD_CombinedHUD_Graph", "EnterScreen"},
    {"UI/Flow/Graph/GLO/GLO_ToolTipManager", "Setup"},
    {"UI/Flow/Graph/HUD/HUD_PC_Overlay", "Show"},
};
// Called on the UI's own thread (from its message handler).
static void start_guest_ui() {
    if (!g_ui_start_at || GetTickCount64() < g_ui_start_at || !g_ui_graph_event) return;
    g_ui_start_at = 0;
    g_portraits_refresh_at = GetTickCount64() + 2000;
    g_portraits_refreshes = 4;
    for (const UiStart& start : kGuestUiStarts) {
        void* entity = nullptr;
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < g_ui_graph_count && !entity; i++)
            if (strcmp(ui_graph_name(g_ui_graphs[i]), start.graph) == 0) entity = g_ui_graphs[i];
        LeaveCriticalSection(&g_lock);
        if (!entity) {
            log_line("UI graph %s not found", start.graph);
        } else if (field<uint8_t>(entity, kUiGraphRunning)) {
            log_line("UI graph %s already runs", start.graph);
        } else {
            alignas(16) uint8_t event[0x40] = {};
            field<uint32_t>(event, 8) = start.event ? event_id(start.event) : kUiGraphStart;
            g_ui_graph_event(entity, event);
            log_line("UI graph %s was sent '%s': %s", start.graph, start.event ? start.event : "start",
                     field<uint8_t>(entity, kUiGraphRunning) ? "it runs" : "it still does not run");
            if (strcmp(start.graph, kHudGraph) == 0) {
                g_hud_visible = field<uint8_t>(entity, kUiGraphRunning) != 0;
                if (g_hud_visible) g_hud_seen = true;
            }
        }
    }
}

// No pause in co-op, on the client either. A menu pauses the game through the UI system: unless its
// "paused" flag (+0x9838) is set already, it stops the client's own clock and asks the server to stop
// the world (which the server refuses while guests play, see time_listener_hook). A client whose clock
// stopped while the server's went on shows the other players' characters where they were, for good.
// The UI checks its pause requests (+0x9830) before taking the clock. Only claim the
// pause while requested. Leaving the flag set during play suppresses basic attacks.
const int kUiPauseRequests = 0x9830;
const int kUiPaused = 0x9838;
static bool g_pause_held = false;

void hold_pause_off(char* ui) {
    if (!ui) return;
    bool coop = g_host ? guests_playing() : g_joined;
    if (coop && field<uint32_t>(ui, kUiPauseRequests)) {
        if (!g_pause_held && field<uint8_t>(ui, kUiPaused)) return; // the game already paused its own clock
        if (g_trace && !g_pause_held) log_line("co-op: keeping the clock running during a UI pause request");
        field<uint8_t>(ui, kUiPaused) = 1;
        g_pause_held = true;
    } else if (g_pause_held) {
        field<uint8_t>(ui, kUiPaused) = 0;
        g_pause_held = false;
        if (g_trace) log_line("co-op: released the UI pause flag");
    }
}

static uintptr_t ui_handler_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    hold_pause_off((char*)self - 0x20);
    start_guest_ui();
    keep_new_character();
    if (category == kUiCategory && type == kUiEnterFrontend && g_join_address[0] && !g_join_posted) {
        g_join_posted = true;
        log_line("the player entered the frontend: asking %s which campaign it plays", g_join_address);
        g_hello = kAskingHost;
        g_hello_next = GetTickCount64() + (ULONGLONG)(kJoinDelay * 1000) - 250;
        post_ui_tick(kJoinDelay);
    }
    ask_host();
    open_creator();
    if (!g_trace) return g_ui_handler(self, message);
    EnterCriticalSection(&g_lock);
    SeenMessage* seen = nullptr;
    for (int i = 0; i < g_ui_seen_count && !seen; i++)
        if (g_ui_seen[i].category == category && g_ui_seen[i].type == type) seen = &g_ui_seen[i];
    if (!seen && g_ui_seen_count < (int)(sizeof g_ui_seen / sizeof *g_ui_seen)) {
        seen = &g_ui_seen[g_ui_seen_count++];
        *seen = {category, type, 0};
    }
    if (seen && seen->count++ < kUiMessagesLogged)
        log_line("UI message %08x/%08x #%d (+0x28 %08x +0x2c %08x +0x30 %08x)", category, type, seen->count,
                 field<uint32_t>(message, 0x28), field<uint32_t>(message, 0x2C), field<uint32_t>(message, 0x30));
    LeaveCriticalSection(&g_lock);
    return g_ui_handler(self, message);
}

// Setup: the UI system's messages and the UI graphs, and the settings of the guest's screens.
void install_ui() {
    char screens[8] = "";
    g_paperdoll_native = GetEnvironmentVariableA("ANCHOR_PAPERDOLL_NATIVE", screens, sizeof screens) && screens[0] == '1';
    g_guest_screens_off = !g_paperdoll_native && GetEnvironmentVariableA("ANCHOR_GUEST_SCREENS", screens, sizeof screens) && screens[0] == '0';
    g_screen_answer_off = GetEnvironmentVariableA("ANCHOR_SCREEN_ANSWER", screens, sizeof screens) && screens[0] == '0';
    g_ui_handler = (ClientPartyHandlerFn)kUiSystemHandler;
    if ((uintptr_t)((void**)kUiSystemMethods)[0] != kUiSystemHandler || !replace_method(kUiSystemMethods, 0, (void*)ui_handler_hook))
        log_line("cannot watch the UI system's messages%s", g_join_address[0] ? ": cannot join from the main menu" : "");
    g_ui_graph_init = (EntityFn)kUiGraphInit;
    g_ui_graph_deinit = (EntityFn)kUiGraphDeinit;
    g_ui_graph_event = (EntityEventFn)kUiGraphEvent;
    void** graph_methods = (void**)kUiGraphMethods;
    if ((uintptr_t)graph_methods[kUiGraphInitSlot] != kUiGraphInit || (uintptr_t)graph_methods[kUiGraphDeinitSlot] != kUiGraphDeinit ||
        (uintptr_t)graph_methods[kUiGraphEventSlot] != kUiGraphEvent ||
        !replace_method(kUiGraphMethods, kUiGraphInitSlot, (void*)ui_graph_init_hook) ||
        !replace_method(kUiGraphMethods, kUiGraphDeinitSlot, (void*)ui_graph_deinit_hook) ||
        !replace_method(kUiGraphMethods, kUiGraphEventSlot, (void*)ui_graph_event_hook)) {
        g_ui_graph_event = nullptr;
        log_line("cannot watch the UI graphs: a guest will get no HUD");
    }
}

// Diagnostics (ANCHOR_TRACE): for six seconds after a file anchor-uitrace appears next to the DLL,
// each distinct (property hash, caller) of the UI system's property methods (+0xA8 get, +0xD8 set).
typedef uintptr_t (*UiPropertyFn)(void*, uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
GAME uintptr_t kUiMainMethods = 0x141EA7E70;
static UiPropertyFn g_ui_get = nullptr, g_ui_set = nullptr;
static ULONGLONG g_ui_trace_until = 0, g_ui_trace_checked = 0;
static uint64_t g_ui_traced[1024];
static int g_ui_traced_count = 0;

static void note_ui_property(const char* what, uint32_t hash, void* back, uintptr_t value) {
    if (!g_ui_trace_until || GetTickCount64() > g_ui_trace_until) return;
    uint64_t key = ((uint64_t)hash << 32) ^ (uint64_t)(uintptr_t)back ^ (what[0] == 's' ? 1 : 0);
    for (int i = 0; i < g_ui_traced_count; i++)
        if (g_ui_traced[i] == key) return;
    if (g_ui_traced_count < 1024) g_ui_traced[g_ui_traced_count++] = key;
    log_line("ui property %s %08x from %p (value %llx)", what, hash, back, (unsigned long long)value);
}

static uintptr_t ui_get_hook(void* ui, uint32_t hash, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    note_ui_property("get", hash, __builtin_return_address(0), a4);
    return g_ui_get(ui, hash, a3, a4, a5, a6, a7);
}

static uintptr_t ui_set_hook(void* ui, uint32_t hash, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    note_ui_property("set", hash, __builtin_return_address(0), a3);
    return g_ui_set(ui, hash, a3, a4, a5, a6, a7);
}

void check_ui_trace() {
    ULONGLONG now = GetTickCount64();
    if (!g_trace || now < g_ui_trace_checked + 500) return;
    g_ui_trace_checked = now;
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-uitrace", path);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(path);
    if (!g_ui_get) {
        g_ui_get = (UiPropertyFn)((uintptr_t*)kUiMainMethods)[0xA8 / 8];
        g_ui_set = (UiPropertyFn)((uintptr_t*)kUiMainMethods)[0xD8 / 8];
        replace_method(kUiMainMethods, 0xA8 / 8, (void*)ui_get_hook);
        replace_method(kUiMainMethods, 0xD8 / 8, (void*)ui_set_hook);
    }
    g_ui_traced_count = 0;
    g_ui_trace_until = now + 6000;
    log_line("diagnostics: UI properties traced for six seconds");
}

}  // namespace anchor
