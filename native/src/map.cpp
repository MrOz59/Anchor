// The map's pins, dynamic pins and sub-area name on a guest's game, and announcing the journal and
// the map to the guest's HUD.

#include "map.h"
#include "backpack.h"
#include "journal.h"
#include "log.h"
#include "side_channel.h"
#include "ui.h"

namespace anchor {

// The map pins' states on the client, sent to the guests as a Mirror.
Mirror g_pins_mirror = {kAskPins, kPins, {}, {}, {}, 0, 0, 0};
// The map's dynamic pins, sent to the guests as a Mirror.
Mirror g_dynamic_pins_mirror = {kAskDynamicPins, kDynamicPins, {}, {}, {}, 0, 0, 0};

// Diagnostics (ANCHOR_TRACE): the first 40 events that the map's sub-area entities get, with the
// stack (see "The local map's sub-area name").
const uintptr_t kMapProxyMethods = 0x141E5B4D0;
static EntityEventFn g_map_proxy_event = nullptr;
static int g_map_proxy_events = 0;

static uintptr_t map_proxy_event_hook(void* self, void* event) {
    if (g_map_proxy_events < 40) {
        g_map_proxy_events++;
        log_line("map sub-area entity %p gets event %08x; stack:", self, field<uint32_t>(event, 8));
        log_stack();
    }
    return g_map_proxy_event(self, event);
}

// Setup, with ANCHOR_TRACE.
void install_map_name_trace() {
    g_map_proxy_event = (EntityEventFn)replace_method(kMapProxyMethods, 5, (void*)map_proxy_event_hook);
}
// A map pin's methods (5 classes, tables from 0x141EA6390) answer for the client (realm 0) from the
// pin's state that the client's map manager keeps: managers by realm at [0x14295E280 + realm * 8]; the
// client's has a map from pin id (pin +0x18) to a u32 of state bits at +0x300 (EASTL: anchor +0x308,
// root +0x318, size +0x320, allocator +0x328; node: right +0, left +8, parent and colour +0x10, key
// +0x18, value +0x1C; lookup 0x143483335), and +0x330 says it is ready. A pin without a state counts
// as shown and enabled. In single player the states come from the side that shares the process with
// the server, so on a guest's game the map was empty and its map showed every pin, also the ones not
// found yet. The host's DLL sends its client's states (u32 count, then u32 pin id and u32 state each;
// then the mini map's two bytes and the u32 sub-area name, both below) whenever they change, and the guest's DLL puts each into its own map with the game's allocator
// (0x143003BE5) and tree insert (0x142FDC766), or updates the one it has.

const uintptr_t kMapManagers = 0x14295E280;
const int kPinStates = 0x300, kPinStatesAnchor = 0x308, kPinStatesSize = 0x320, kPinStatesAllocator = 0x328, kMapReady = 0x330;
static ULONGLONG g_pins_built = 0;
static bool g_pins_changed = false;  // guest: a new version of the pins went in (see announce_journal_and_map)
static char g_radar_shown[2] = {1, 1};  // guest: the host's mini map's +0x110 and +0x111

// The HUD's mini map (UIRadarComp, table 0x141E93B30) registers callbacks with the client's map
// manager (+0x370: tree, anchor +0x378, root +0x388; node +0x18 the object, +0x20 the function) that
// mark it for a rebuild (+0x220, +0x221); the rebuild (0x143533180) draws pins only while +0x111 is set,
// which the host's game sets with its level (the mini map's on/off; +0x110 the same for the map). The
// host sends both bytes with the pins, and the guest's mini map gets them and a rebuild after each
// version.
const uintptr_t kRadarMethods = 0x141E93B30;
const int kMapCallbacks = 0x370, kRadarShown = 0x110, kRadarDirty = 0x220;

// The local map's sub-area name ("Gracevine" under "The Emerald Graves"): the string id at
// UIMapCompData +0x5DC. The map's sub-area entities (ClientBWMapProxyEntity, table 0x141E5B4D0; event
// handler slot 5) write their RegionStringID there on event D44B5578 and clear it on D9AC3E63. Both
// come from the server as player events (NetworkLogicFirePlayerEventMessage 5E4A62AC, client listener
// 0x143A68857: +0x40 event indexes, +0x48 the player's id, +0x50 the entity), and the server's sub-area
// triggers fire them for the host's player only, never for a guest's (checked 2026-12-08: the guest's
// client gets other player events for its own player, none of these). So a guest's map showed no
// name. The host sends its id with the pins, and the guest's DLL writes it: the party's sub-area, as the
// game counts the party where its leader is. The UI's component data by type: 0x143A172E0(), then its
// method at +0x1A8 (type, 1).
const uintptr_t kUiComponents = 0x143A172E0, kUIMapCompDataType = 0x142D92CA0;
const int kMapSubArea = 0x5DC;
static uint32_t g_sub_area = 0;  // guest: the host's sub-area name
static bool g_sub_area_known = false;
static ULONGLONG g_sub_area_checked = 0;

static char* ui_map_data() {
    void* components = ((void* (*)())kUiComponents)();
    if (!components) return nullptr;
    return ((char* (*)(void*, uintptr_t, bool))(*(uintptr_t**)components)[0x1A8 / 8])(components, kUIMapCompDataType, true);
}

static char* find_radar(char* manager) {
    char* anchor = manager + kMapCallbacks + 8;
    char* stack[64];
    int depth = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while (node || depth) {
        if (node && node != anchor) {
            if (depth < 64) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        char* object = field<char*>(node, 0x18);
        if (object && *(uintptr_t*)object == kRadarMethods) return object;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    return nullptr;
}

// Host, from the party HUD's update (the client's thread).
void build_pins() {
    ULONGLONG now = GetTickCount64();
    if (now < g_pins_built + 1000) return;
    g_pins_built = now;
    char* manager = *(char**)kMapManagers;
    if (!manager) return;
    char* anchor = manager + kPinStatesAnchor;
    uint32_t count = field<uint32_t>(manager, kPinStatesSize);
    if (count > 200000) return;
    char* data = (char*)malloc(4 + count * 8 + 6);
    if (!data) return;
    uint32_t* pairs = (uint32_t*)(data + 4);
    uint32_t found = 0;
    char* stack[128];
    int depth = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && found < count) {
        if (node && node != anchor) {
            if (depth < 128) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        pairs[found * 2] = field<uint32_t>(node, 0x18);
        pairs[found * 2 + 1] = field<uint32_t>(node, 0x1C);
        found++;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    memcpy(data, &found, 4);
    char* radar = find_radar(manager);
    data[4 + found * 8] = radar ? field<char>(radar, kRadarShown) : 1;
    data[4 + found * 8 + 1] = radar ? field<char>(radar, kRadarShown + 1) : 1;
    char* map_data = ui_map_data();
    uint32_t sub_area = map_data ? field<uint32_t>(map_data, kMapSubArea) : 0;
    memcpy(data + 4 + found * 8 + 2, &sub_area, 4);
    EnterCriticalSection(&g_lock);
    bool changed = mirror_offer(g_pins_mirror, data, 4 + found * 8 + 6);
    uint32_t version = g_pins_mirror.sending.version;
    LeaveCriticalSection(&g_lock);
    if (changed) log_line("map pins: version %u for the guests (%u pin states)", version, found);
}

// Guest: one pin's state into the client's map, as the game's own insert does it.
static bool put_pin_state(char* manager, uint32_t id, uint32_t state) {
    char* anchor = manager + kPinStatesAnchor;
    char* parent = anchor;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while (node && node != anchor) {
        int32_t key = field<int32_t>(node, 0x18);
        if (key == (int32_t)id) {
            field<uint32_t>(node, 0x1C) = state;
            return true;
        }
        parent = node;
        node = (char*)(field<uintptr_t>(node, (int32_t)id < key ? 8 : 0) & ~(uintptr_t)1);
    }
    char* fresh = (char*)((void* (*)(void*, size_t, size_t, int, int))kTreeAllocate)(manager + kPinStatesAllocator, 0x20, 4, 0, 0);
    if (!fresh) return false;
    field<uint32_t>(fresh, 0x18) = id;
    field<uint32_t>(fresh, 0x1C) = state;
    int side = parent == anchor || (int32_t)id < field<int32_t>(parent, 0x18) ? 0 : 1;
    ((void (*)(void*, void*, void*, int))kTreeInsert)(fresh, parent, anchor, side);
    field<uint32_t>(manager, kPinStatesSize)++;
    return true;
}

// Guest, from the party HUD's update (the client's thread).
void apply_pins() {
    char* manager = *(char**)kMapManagers;
    if (!manager) return;  // the snapshot waits for the level's map manager
    EnterCriticalSection(&g_lock);
    Backpack pending = g_pins_mirror.pending;
    if (pending.ready) g_pins_mirror.pending = {};
    LeaveCriticalSection(&g_lock);
    if (!pending.ready) return;
    uint32_t count = 0;
    if (pending.size >= 4) memcpy(&count, pending.data, 4);
    if (pending.size != 4 + (uint64_t)count * 8 + 6) {
        log_line("map pins: version %u from the host does not hold what it says (%u bytes): asking for it again", pending.version, pending.size);
        EnterCriticalSection(&g_lock);
        g_pins_mirror.have = 0;
        LeaveCriticalSection(&g_lock);
        free(pending.data);
        return;
    }
    const uint32_t* pairs = (const uint32_t*)(pending.data + 4);
    uint32_t put = 0;
    for (uint32_t i = 0; i < count; i++)
        if (put_pin_state(manager, pairs[i * 2], pairs[i * 2 + 1])) put++;
    field<uint8_t>(manager, kMapReady) = 1;
    g_pins_changed = true;
    g_radar_shown[0] = pending.data[4 + count * 8];
    g_radar_shown[1] = pending.data[4 + count * 8 + 1];
    memcpy(&g_sub_area, pending.data + 4 + count * 8 + 2, 4);
    g_sub_area_known = true;
    log_line("map pins: version %u in your game (%u of %u pin states; your map now has %u)", pending.version, put, count,
             field<uint32_t>(manager, kPinStatesSize));
    free(pending.data);
}
// Pins that the level's logic shows and hides at run time (quest objectives, a "!" for a quest to
// take) are records of 0x40 bytes that the client's map manager keeps per map: a tree at +0x38 (anchor
// +0x38, root +0x48; node key +0x18 = the map's GUID, +0x28/+0x30 the records' begin and end).
// Record: +0 its asset, +8 its GUID, +0x20 position, +0x2C ?, +0x30 floor, +0x34 flags (bit 0 shown,
// bit 4 gone, bit 5 floor to work out, bits 7-8 the realm). The map screen's list (0x1434895E9) takes
// the shown ones. Every game has the same records; the host's level turns them on and off, so on a
// guest's game none was shown. The host's DLL sends its client's records (u32 map count; per map its
// GUID and u32 record count; per record its GUID and its bytes +0x20..+0x37) whenever they change, and
// the guest's DLL copies them onto its records with the same GUIDs (keeping its own realm bits).

const int kDynamicPinMaps = 0x38, kDynamicPinRecord = 0x40, kDynamicPinTail = 0x20, kDynamicPinTailSize = 0x18;
const uint32_t kDynamicPinRealmBits = 0x180;
static ULONGLONG g_dynamic_pins_built = 0;
static uint32_t g_dynamic_pins_logged = 0;  // host: what the log last told (see build_dynamic_pins)

// The map nodes of a client map manager's dynamic pins, in a fixed order (in-order walk).
static int dynamic_pin_maps(char* manager, char** maps, int capacity) {
    char* anchor = manager + kDynamicPinMaps;
    char* stack[64];
    int depth = 0, count = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && count < capacity) {
        if (node && node != anchor) {
            if (depth < 64) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        maps[count++] = node;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    return count;
}

// Host, from the party HUD's update (the client's thread).
void build_dynamic_pins() {
    ULONGLONG now = GetTickCount64();
    if (now < g_dynamic_pins_built + 1000) return;
    g_dynamic_pins_built = now;
    char* manager = *(char**)kMapManagers;
    if (!manager) return;
    char* maps[256];
    int count = dynamic_pin_maps(manager, maps, 256);
    uint32_t size = 4, records = 0;
    for (int i = 0; i < count; i++) {
        char* begin = field<char*>(maps[i], 0x28);
        char* end = field<char*>(maps[i], 0x30);
        uint32_t n = begin && end > begin ? (uint32_t)((end - begin) / kDynamicPinRecord) : 0;
        size += 20 + n * (16 + kDynamicPinTailSize);
        records += n;
    }
    char* data = (char*)malloc(size);
    if (!data) return;
    char* at = data;
    memcpy(at, &count, 4);
    at += 4;
    for (int i = 0; i < count; i++) {
        char* begin = field<char*>(maps[i], 0x28);
        char* end = field<char*>(maps[i], 0x30);
        uint32_t n = begin && end > begin ? (uint32_t)((end - begin) / kDynamicPinRecord) : 0;
        memcpy(at, maps[i] + 0x18, 16);
        memcpy(at + 16, &n, 4);
        at += 20;
        for (uint32_t k = 0; k < n; k++) {
            char* record = begin + k * kDynamicPinRecord;
            memcpy(at, record + 8, 16);
            memcpy(at + 16, record + kDynamicPinTail, kDynamicPinTailSize);
            at += 16 + kDynamicPinTailSize;
        }
    }
    // A pin that follows something that moves changes its position every frame: the log tells only
    // when the shown ones change.
    uint32_t shown = 0, signature = 2166136261u;
    for (const char* look = data + 4; look < at;) {
        uint32_t n;
        memcpy(&n, look + 16, 4);
        look += 20;
        for (uint32_t k = 0; k < n; k++, look += 16 + kDynamicPinTailSize) {
            uint32_t flags;
            memcpy(&flags, look + 16 + 0x14, 4);
            if (!(flags & 1)) continue;
            shown++;
            for (int b = 0; b < 16; b++) signature = (signature ^ (uint8_t)look[b]) * 16777619u;
        }
    }
    EnterCriticalSection(&g_lock);
    bool changed = mirror_offer(g_dynamic_pins_mirror, data, size);
    uint32_t version = g_dynamic_pins_mirror.sending.version;
    LeaveCriticalSection(&g_lock);
    if (changed && signature != g_dynamic_pins_logged) {
        g_dynamic_pins_logged = signature;
        log_line("map dynamic pins: version %u for the guests (%d maps, %u records, %u shown)", version, count, records, shown);
    }
}

// Guest, from the party HUD's update (the client's thread).
void apply_dynamic_pins() {
    // The snapshot waits for the level's map manager and its maps' records.
    char* manager = *(char**)kMapManagers;
    char* maps[256];
    int local = manager ? dynamic_pin_maps(manager, maps, 256) : 0;
    if (!local) return;
    EnterCriticalSection(&g_lock);
    Backpack pending = g_dynamic_pins_mirror.pending;
    if (pending.ready) g_dynamic_pins_mirror.pending = {};
    LeaveCriticalSection(&g_lock);
    if (!pending.ready) return;
    const char* at = pending.data;
    const char* end = pending.data + pending.size;
    uint32_t count = 0, copied = 0, missing = 0, shown = 0, flags_changed = 0;
    if (pending.size >= 4) memcpy(&count, at, 4);
    at += 4;
    for (uint32_t i = 0; i < count && at + 20 <= end; i++) {
        const char* guid = at;
        uint32_t n;
        memcpy(&n, at + 16, 4);
        at += 20;
        if (at + (size_t)n * (16 + kDynamicPinTailSize) > end) break;
        char* map = nullptr;
        for (int k = 0; k < local && !map; k++)
            if (memcmp(maps[k] + 0x18, guid, 16) == 0) map = maps[k];
        char* begin = map ? field<char*>(map, 0x28) : nullptr;
        char* stop = map ? field<char*>(map, 0x30) : nullptr;
        for (uint32_t r = 0; r < n; r++, at += 16 + kDynamicPinTailSize) {
            char* record = nullptr;
            for (char* look = begin; look && look + kDynamicPinRecord <= stop && !record; look += kDynamicPinRecord)
                if (memcmp(look + 8, at, 16) == 0) record = look;
            if (!record) {
                missing++;
                continue;
            }
            uint32_t before = field<uint32_t>(record, 0x34);
            uint32_t own = before & kDynamicPinRealmBits;
            memcpy(record + kDynamicPinTail, at + 16, kDynamicPinTailSize);
            field<uint32_t>(record, 0x34) = (field<uint32_t>(record, 0x34) & ~kDynamicPinRealmBits) | own;
            if ((before ^ field<uint32_t>(record, 0x34)) & 0x7F) flags_changed++;
            copied++;
            if (field<uint32_t>(record, 0x34) & 1) shown++;
        }
    }
    // Only a change of what shows makes the map and the mini map take the pins again (a moving pin's
    // position alone does not), and only that is logged.
    if (flags_changed) {
        g_pins_changed = true;
        log_line("map dynamic pins: version %u in your game (%u records copied, %u shown, %u not found)", pending.version, copied,
                 shown, missing);
    }
    free(pending.data);
}

// The HUD's quest tracker and mini map, and the map screen, are made by UI components that hear the
// client journal's and the client map manager's "created" messages (UI handler 0x14352F692:
// JournalSystemEntityCreatedMessage C79D5BD1 registers callbacks with the client journal, +0x340 and
// +0x370; BWMapManagerCreatedMessage B92952B4 sets the map up; BWMapMultiplayerMapPinsUpdatedMessage
// FB7C4310 marks the pins for an update). A guest's game posts the first two when its level loads,
// before the guest's DLL starts its HUD, so its tracker stayed empty and its mini map showed no pins.
// Once the HUD shows and the host's journal and pins came, the guest's DLL posts them again, once per
// client journal and map manager, as the game does (0x143F25267 and 0x1434846DD), and the third after
// each new version of the pins.
const uintptr_t kPostJournalCreated = 0x143F25267;  // posts JournalSystemEntityCreatedMessage
const uintptr_t kMapCreatedMessage = 0x144B2B474, kPinsUpdatedMessage = 0x144B2B4A3;  // make them
const uintptr_t kLocalMessageRelease = 0x1438BBD35;
// The client journal's message handler (method 0 of its table, this = the journal): on
// JournalServerSetActiveQuestMessage (5B428A62; +0x40 quests to add, +0x48 to take out, u32 hashes
// with the count at -4) it updates its active quests and then tells its callbacks (+0x370) in any
// case: with both lists empty it only tells them.
const uintptr_t kClientJournalHandler = 0x143F2595F;
const uint32_t kJournalCategory = 0xD9F3ECA4, kSetActiveQuest = 0x5B428A62;
static void* g_journal_announced = nullptr;
static void* g_map_announced = nullptr;
static uint32_t g_journal_told = 0;  // the last journal version the HUD was told about
const int kClientJournalLoaded = 0x410;  // client journal: set once its data is in (the HUD's quest tracker waits for it)
static bool g_radar_dirty = true;

static void tell_journal_callbacks(void* journal) {
    static uint32_t empty[2] = {0, 0};
    alignas(16) uint8_t message[0x60] = {};
    field<uint32_t>(message, 8) = kJournalCategory;
    field<uint32_t>(message, 0xC) = kSetActiveQuest;
    field<uint32_t*>(message, 0x40) = &empty[1];
    field<uint32_t*>(message, 0x48) = &empty[1];
    ((void (*)(void*, void*))kClientJournalHandler)(journal, message);
}

static void post_local(uintptr_t make) {
    char* globals = *(char**)kClientGlobals;
    if (!globals) return;
    alignas(16) uint8_t message[0x60] = {};
    ((void (*)(void*))make)(message);
    ((void (*)(void*, void*))kPostMessage)(globals + 8, message);
    ((void (*)(void*))kLocalMessageRelease)(message);
}

// Guest, from the party HUD's update (the client's thread).
static ULONGLONG g_hud_seen_at = 0;

static void* g_level_journal = nullptr;  // the client journal of the level being played, and since when
static ULONGLONG g_level_journal_at = 0;

void announce_journal_and_map() {
    void* journal = *(void**)kClientJournal;
    ULONGLONG now = GetTickCount64();
    if (journal != g_level_journal) {  // a new level (also after a region change): its HUD comes later
        g_level_journal = journal;
        g_level_journal_at = now;
    }
    if (!g_hud_visible || !g_hud_seen) return;
    if (!g_hud_seen_at) g_hud_seen_at = now;
    // The HUD's components are made a moment after its graph starts.
    if (now < g_hud_seen_at + 3000 || now < g_level_journal_at + 3000) return;
    if (journal && journal != g_journal_announced && g_journal_hidden_ready) {
        g_journal_announced = journal;
        g_journal_told = 0;
        ((void (*)())kPostJournalCreated)();
        log_line("journal: your HUD's quest tracker is told the journal is here");
    }
    if (journal && journal == g_journal_announced && g_journal_mirror.have != g_journal_told) {
        g_journal_told = g_journal_mirror.have;
        field<uint8_t>(journal, kClientJournalLoaded) = 1;  // the quest tracker waits for it
        tell_journal_callbacks(journal);
    }
    void* map = *(void**)kMapManagers;
    if (map && map != g_map_announced && field<uint8_t>(map, kMapReady)) {
        g_map_announced = map;
        g_pins_changed = false;
        post_local(kMapCreatedMessage);
        post_local(kPinsUpdatedMessage);
        g_radar_dirty = true;
        log_line("map pins: your mini map and map are told the map manager is here");
    } else if (map && g_pins_changed) {
        g_pins_changed = false;
        post_local(kPinsUpdatedMessage);
        g_radar_dirty = true;
    }
    char* radar = map ? find_radar((char*)map) : nullptr;
    if (radar && (g_radar_dirty || field<char>(radar, kRadarShown) != g_radar_shown[0] || field<char>(radar, kRadarShown + 1) != g_radar_shown[1])) {
        g_radar_dirty = false;
        field<char>(radar, kRadarShown) = g_radar_shown[0];
        field<char>(radar, kRadarShown + 1) = g_radar_shown[1];
        field<uint8_t>(radar, kRadarDirty) = 1;
        field<uint8_t>(radar, kRadarDirty + 1) = 1;
    }
    if (g_sub_area_known && now >= g_sub_area_checked + 500) {
        g_sub_area_checked = now;
        char* map_data = ui_map_data();
        if (map_data && field<uint32_t>(map_data, kMapSubArea) != g_sub_area) {
            field<uint32_t>(map_data, kMapSubArea) = g_sub_area;
            log_line("map: your local map's sub-area name is now the host's (%08x)", g_sub_area);
        }
    }
}

}  // namespace anchor
