// The party's backpack on a guest's game: the host's snapshot of the server inventory, its
// transfer, and the guest's copy.

#include "backpack.h"
#include "secure.h"
#include "hud.h"
#include "log.h"
#include "party.h"
#include "side_channel.h"

namespace anchor {

Backpack g_backpack;          // host: the latest snapshot; guest: the one being received
static Backpack g_backpack_pending;  // guest: a complete snapshot not put into the game yet
static uint32_t g_backpack_have = 0; // guest: the newest version received whole
static ULONGLONG g_backpack_asked = 0;

uint32_t backpack_first_missing(const Backpack& backpack) {
    if (!backpack.data) return 0;
    uint32_t pieces = (backpack.size + kBackpackChunk - 1) / kBackpackChunk, first = 0;
    while (first < pieces && backpack.pieces[first]) first++;
    return first;
}

// Host: up to 8 pieces of the snapshot from `first`. Call with g_lock held.
void send_backpack(SOCKET udp, const sockaddr_in& to, uint32_t first) {
    char datagram[9 + 16 + kBackpackChunk];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kBackpack;
    uint32_t pieces = (g_backpack.size + kBackpackChunk - 1) / kBackpackChunk;
    for (uint32_t piece = first; piece < first + 8 && piece < pieces; piece++) {
        uint32_t offset = piece * kBackpackChunk;
        uint32_t length = g_backpack.size - offset < kBackpackChunk ? g_backpack.size - offset : kBackpackChunk;
        memcpy(datagram + 9, &g_backpack.version, 4);
        memcpy(datagram + 13, &g_backpack.size, 4);
        memcpy(datagram + 17, &offset, 4);
        memcpy(datagram + 21, &length, 4);
        memcpy(datagram + 25, g_backpack.data + offset, length);
        send_sealed(udp, datagram, 25 + length, to);
    }
}

// Guest: one piece; a snapshot that completes waits for the game's thread. Call with g_lock held.
void receive_backpack(const char* data, int size) {
    if (size < 16) return;
    uint32_t version, total, offset, length;
    memcpy(&version, data, 4);
    memcpy(&total, data + 4, 4);
    memcpy(&offset, data + 8, 4);
    memcpy(&length, data + 12, 4);
    if (size < 16 || version <= g_backpack_have || !piece_fits(total, offset, length, size - 16, kBackpackChunk, kBackpackMax)) return;
    if (g_backpack.version != version || !g_backpack.data) {
        free(g_backpack.data);
        g_backpack = {};
        g_backpack.data = (char*)malloc(total ? total : 1);
        if (!g_backpack.data) return;
        g_backpack.size = total;
        g_backpack.version = version;
    }
    if (total != g_backpack.size) return;
    memcpy(g_backpack.data + offset, data + 16, length);
    g_backpack.pieces[offset / kBackpackChunk] = 1;
    if (backpack_first_missing(g_backpack) * kBackpackChunk < total) return;
    free(g_backpack_pending.data);
    g_backpack_pending = g_backpack;
    g_backpack_pending.ready = true;
    g_backpack_have = version;
    g_backpack = {};
}

// Guest: asks for newer versions every second, and for missing pieces quickly. Call with g_lock held.
void ask_backpack(SOCKET udp, const sockaddr_in& host) {
    ULONGLONG now = GetTickCount64();
    if (now < g_backpack_asked + (g_backpack.data ? 30 : 1000)) return;
    g_backpack_asked = now;
    char ask[9 + 12];
    memcpy(ask, kSideMagic, 8);
    ask[8] = kAskBackpack;
    uint32_t first = backpack_first_missing(g_backpack);
    memcpy(ask + 9, &g_backpack_have, 4);
    memcpy(ask + 13, &g_backpack.version, 4);
    memcpy(ask + 17, &first, 4);
    send_sealed(udp, ask, sizeof ask, host);
}

// The party's backpack. Each human server player has an inventory (BWInventory, server class table
// 0x141E3B3B0) at [player + [0x142655070] + 0x38]; the host's (the first human's, 0x143BA4171) holds the
// party's items, which is where loot goes; a guest's starts empty and stays so. Items are kept in an EASTL
// tree at +0x18 (anchor +0x20: +0 rightmost, +8 leftmost, +0x10 root; size +0x38; node: +0 right, +8
// left, +0x10 parent with the colour in the low bit, +0x18 item id = item +0x2C, +0x20 item). Changes
// queue 8-byte operations {type, item id} at +0xB0..+0xC0 (1 item added or changed, 2 removed, 3 clear;
// 0x143344CC6 queues a full sync), and method 0 (0x14334748B) writes the queue into a bit stream
// (0x14333922F per operation: 3-bit type, then for 1 the item as the network writes it, 0x1432633D0)
// and empties it. That stream reaches only the host's own client, whose backpack (BWInventory, table
// 0x141E3B360, at [local player + [0x1426577D0] + 0x30]) reads it with method 1 (0x143343AD5: operations
// until type 0, each by 0x143338190; type 1 makes a client item, 0x1432533A8, and replaces the one with
// its id). A guest's game therefore had an empty backpack (0/60).
//
// The host's DLL, on the server's thread, writes each item of the party's backpack with the game's own
// operation writer into a bit stream of its own (operation 1 and the end), and keeps the records as a
// snapshot that it sends to its guests (see kBackpack). A guest's DLL, on its game's thread, puts the
// differences into its own backpack with the game's reader: a removal for each item no longer there
// and the record of each item that is new or changed, so a screen that shows the backpack keeps its items.
// Bit streams: an object of 0x1A0 bytes made by 0x14303A16D (object, arena, 0) and freed by 0x14303A9AA;
// its reader at +0 takes a buffer with 0x14303EBA0 (reader, bytes, bits, 0), its writer at +0x80 with
// 0x14303EC30 (writer, bytes, size, 0). Both keep the bits in big-endian 32-bit words, most significant
// bit first; the writer keeps the word it is filling at +0x28 (address +0x30, bit count +0x1C, overflow
// flag +0x38).
const uintptr_t kServerPlayerExtension = 0x142655070, kClientPlayerExtension = 0x1426577D0;  // u32 offsets
const uintptr_t kServerInventoryMethods = 0x141E3B3B0, kClientInventoryMethods = 0x141E3B360;
const uintptr_t kInventoryWriteOperation = 0x14333922F;  // (inventory, {type, id}, writer)
const uintptr_t kStreamMake = 0x14303A16D, kStreamFree = 0x14303A9AA, kStreamArena = 0x1426C7E70;
const uintptr_t kStreamReadFrom = 0x14303EBA0, kStreamWriteTo = 0x14303EC30;
const int kStreamSize = 0x400;     // more than the object needs
const int kStreamWriter = 0x80;
const uint32_t kItemRecordMax = 16384;
typedef void (*StreamMakeFn)(void* stream, void* arena, int packers);
typedef void (*StreamFreeFn)(void* stream);
typedef void (*StreamBufferFn)(void* stream, void* bytes, uint32_t size, uintptr_t unknown);
typedef void (*WriteOperationFn)(void* inventory, const uint32_t* operation, void* writer);
typedef void (*ReadOperationsFn)(void* inventory, void* reader);
static ULONGLONG g_backpack_built_at = 0;
static int g_backpack_logs = 0;

static char* party_backpack() {
    void* players = server_globals() ? field<void*>(server_globals(), 0x60) : nullptr;
    char* host = players ? (char*)((void* (*)(void*))kFirstHuman)(players) : nullptr;
    char* inventory = host ? field<char*>(host, *(uint32_t*)kServerPlayerExtension + 0x38) : nullptr;
    return inventory && field<uintptr_t>(inventory, 0) == kServerInventoryMethods ? inventory : nullptr;
}

static char* client_backpack() {
    char* player = (char*)local_client_player();
    char* inventory = player ? field<char*>(player, *(uint32_t*)kClientPlayerExtension + 0x30) : nullptr;
    return inventory && field<uintptr_t>(inventory, 0) == kClientInventoryMethods ? inventory : nullptr;
}

// In-order walk of an inventory's item tree.
static char* first_item_node(char* inventory) {
    char* node = field<char*>(inventory, 0x28);
    return node == inventory + 0x20 ? nullptr : node;
}

static char* next_item_node(char* inventory, char* node) {
    char* anchor = inventory + 0x20;
    char* right = field<char*>(node, 0);
    if (right) {
        node = right;
        while (field<char*>(node, 8)) node = field<char*>(node, 8);
        return node;
    }
    char* parent = (char*)(field<uintptr_t>(node, 0x10) & ~(uintptr_t)1);
    while (parent != anchor && field<char*>(parent, 0) == node) {
        node = parent;
        parent = (char*)(field<uintptr_t>(node, 0x10) & ~(uintptr_t)1);
    }
    return parent == anchor ? nullptr : parent;
}

// Host, on the server's thread: one item's record (operation 1, then the end) into `out`; its size, or 0.
static uint32_t write_item_record(char* inventory, uint32_t id, char* stream, char* out) {
    char* writer = stream + kStreamWriter;
    memset(out, 0, kItemRecordMax);
    ((StreamBufferFn)kStreamWriteTo)(writer, out, kItemRecordMax, 0);
    uint32_t operation[2] = {1, id}, end[2] = {0, 0};
    ((WriteOperationFn)kInventoryWriteOperation)(inventory, operation, writer);
    ((WriteOperationFn)kInventoryWriteOperation)(inventory, end, writer);
    if (field<uint8_t>(writer, 0x38)) return 0;
    uint32_t bits = field<uint32_t>(writer, 0x1C);
    if (bits & 31) *field<uint32_t*>(writer, 0x30) = _byteswap_ulong(field<uint32_t>(writer, 0x28));
    return (bits + 31) / 32 * 4;
}

// Host, on the server's thread, every second while a guest plays: a new snapshot when the backpack changed.
void build_backpack() {
    ULONGLONG now = GetTickCount64();
    if (!g_guest_count || now < g_backpack_built_at + 1000) return;
    g_backpack_built_at = now;
    char* inventory = party_backpack();
    if (!inventory) return;
    alignas(16) static char stream[kStreamSize];
    static char record[kItemRecordMax];
    uint32_t capacity = 64 * 1024, size = 4, count = 0;
    char* snapshot = (char*)malloc(capacity);
    if (!snapshot) return;
    memset(stream, 0, sizeof stream);
    ((StreamMakeFn)kStreamMake)(stream, (void*)kStreamArena, 0);
    bool whole = true;
    for (char* node = first_item_node(inventory); node && whole; node = next_item_node(inventory, node)) {
        uint32_t id = field<uint32_t>(node, 0x18);
        uint32_t length = write_item_record(inventory, id, stream, record);
        if (!length) continue;  // an item the network cannot write
        while (size + 8 + length > capacity) {
            char* bigger = capacity < kBackpackMax ? (char*)realloc(snapshot, capacity * 2) : nullptr;
            if (!bigger) {
                whole = false;
                break;
            }
            snapshot = bigger;
            capacity *= 2;
        }
        if (!whole) break;
        memcpy(snapshot + size, &id, 4);
        memcpy(snapshot + size + 4, &length, 4);
        memcpy(snapshot + size + 8, record, length);
        size += 8 + length;
        count++;
    }
    ((StreamFreeFn)kStreamFree)(stream);
    memcpy(snapshot, &count, 4);
    if (!whole) {
        if (g_backpack_logs++ < 10) log_line("backpack: too large to send (%u items so far)", count);
        free(snapshot);
        return;
    }
    EnterCriticalSection(&g_lock);
    if (g_backpack.ready && g_backpack.size == size && memcmp(g_backpack.data, snapshot, size) == 0) {
        free(snapshot);
    } else {
        free(g_backpack.data);
        g_backpack.data = snapshot;
        g_backpack.size = size;
        g_backpack.version++;
        g_backpack.ready = true;
        if (g_backpack_logs++ < 30)
            log_line("backpack: version %u for the guests, %u of %llu items, %u bytes", g_backpack.version, count,
                     (unsigned long long)field<uint64_t>(inventory, 0x38), size);
    }
    LeaveCriticalSection(&g_lock);
}

// Guest, on the game's thread: reads operations from `bytes` into the backpack.
static void read_into_backpack(char* inventory, char* bytes, uint32_t size) {
    alignas(16) static char stream[kStreamSize];
    memset(stream, 0, sizeof stream);
    ((StreamMakeFn)kStreamMake)(stream, (void*)kStreamArena, 0);
    ((StreamBufferFn)kStreamReadFrom)(stream, bytes, size * 8, 0);
    ((ReadOperationsFn)(field<void**>(inventory, 0)[1]))(inventory, stream);
    ((StreamFreeFn)kStreamFree)(stream);
}

// A snapshot's record for an id, or null.
static const char* find_record(const Backpack& snapshot, uint32_t id, uint32_t* length) {
    if (!snapshot.data || snapshot.size < 4) return nullptr;
    uint32_t count, at = 4;
    memcpy(&count, snapshot.data, 4);
    for (uint32_t i = 0; i < count && at + 8 <= snapshot.size; i++) {
        uint32_t item, size;
        memcpy(&item, snapshot.data + at, 4);
        memcpy(&size, snapshot.data + at + 4, 4);
        if (size > snapshot.size - at - 8) return nullptr;
        if (item == id) {
            *length = size;
            return snapshot.data + at + 8;
        }
        at += 8 + size;
    }
    return nullptr;
}

static Backpack g_backpack_applied;  // guest: the snapshot its backpack holds
static int g_backpack_applies = 0;

// A guest's game has no plot flags (the plot system lives with the server), and its client's plot
// manager ([0x142AC8D98]) is null. The Inventory screen asks, for an item that can be equipped, whether
// InventoryConfiguration's DisableEquip plot condition holds (0x1435BD0DB -> evaluator 0x14404B222:
// condition +0x08 kind, 1 a plot flag and 2 a condition object, both asked of that manager; +0x1C the
// value that makes it hold), so that crashed the guest once its backpack had items. With kind 0 the
// evaluator takes the flag as unset, as it does for any condition without a flag: the guest's DLL
// gives its own settings' DisableEquip that kind.
const uintptr_t kSettingsRegistry = 0x142916C80, kFindSettings = 0x1430524BD, kInventoryConfigurationType = 0x142D67060;
const int kDisableEquipCondition = 0x58;
static bool g_equip_condition_cleared = false;

static void clear_equip_condition() {
    if (g_equip_condition_cleared) return;
    void* registry = *(void**)kSettingsRegistry;
    char* configuration = registry ? (char*)((void* (*)(void*, void*))kFindSettings)(registry, (void*)kInventoryConfigurationType) : nullptr;
    if (!configuration) return;
    g_equip_condition_cleared = true;
    uint32_t& kind = field<uint32_t>(configuration, kDisableEquipCondition + 8);
    log_line("backpack: the equip plot condition (kind %u, holds at %u) is taken as unset on your game", kind,
             field<uint8_t>(configuration, kDisableEquipCondition + 0x1C));
    kind = 0;
}

// Guest, on the game's thread: puts a complete snapshot into its backpack, as differences.
static char* g_backpack_inventory = nullptr;  // guest: the backpack the snapshots went into

void apply_backpack() {
    clear_equip_condition();
    char* inventory = client_backpack();
    if (!inventory) return;
    if (inventory != g_backpack_inventory) {
        // A new level (or a new connection) made a new, empty backpack: start again from the whole snapshot.
        g_backpack_inventory = inventory;
        EnterCriticalSection(&g_lock);
        g_backpack_have = 0;
        free(g_backpack.data);
        g_backpack = {};
        LeaveCriticalSection(&g_lock);
        free(g_backpack_applied.data);
        g_backpack_applied = {};
    }
    Backpack snapshot = {};
    EnterCriticalSection(&g_lock);
    if (g_backpack_pending.ready) {
        snapshot = g_backpack_pending;
        g_backpack_pending = {};
    }
    LeaveCriticalSection(&g_lock);
    if (!snapshot.ready) return;
    // Items the backpack has that the snapshot has not: a removal each (operation 2, the id, the end).
    uint32_t gone[512], gone_count = 0, length = 0;
    for (char* node = first_item_node(inventory); node && gone_count < 512; node = next_item_node(inventory, node)) {
        uint32_t id = field<uint32_t>(node, 0x18);
        if (!find_record(snapshot, id, &length)) gone[gone_count++] = id;
    }
    for (uint32_t i = 0; i < gone_count; i++) {
        uint32_t words[2] = {_byteswap_ulong((2u << 29) | (gone[i] >> 3)), _byteswap_ulong((gone[i] & 7) << 29)};
        read_into_backpack(inventory, (char*)words, sizeof words);
    }
    // Items that are new or changed: their records.
    uint32_t count = 0, at = 4, changed = 0;
    memcpy(&count, snapshot.data, 4);
    for (uint32_t i = 0; i < count && at + 8 <= snapshot.size; i++) {
        uint32_t id, size, before = 0;
        memcpy(&id, snapshot.data + at, 4);
        memcpy(&size, snapshot.data + at + 4, 4);
        if (size > snapshot.size - at - 8) break;
        char* record = snapshot.data + at + 8;
        const char* old = find_record(g_backpack_applied, id, &before);
        bool present = false;
        for (char* node = first_item_node(inventory); node && !present; node = next_item_node(inventory, node))
            present = field<uint32_t>(node, 0x18) == id;
        if (!present || !old || before != size || memcmp(old, record, size) != 0) {
            read_into_backpack(inventory, record, size);
            changed++;
        }
        at += 8 + size;
    }
    if (g_backpack_applies++ < 30)
        log_line("backpack: version %u in your game: %u items, %u new or changed, %u gone (now %llu)", snapshot.version, count,
                 changed, gone_count, (unsigned long long)field<uint64_t>(inventory, 0x38));
    free(g_backpack_applied.data);
    g_backpack_applied = snapshot;
}

// Host: a guest's item requests (equip, upgrade, destroy, mark to sell, new flags, potions) reach the
// server's item manager (listener at manager +0x120, table 0x141DFD4B0, 0x14325CA0F), which finds the
// items in the sending player's inventory (0x14333D9D0). For a guest that is its own, empty one: while
// the manager handles a guest's message, the guest's player keeps the party's backpack instead.
const uintptr_t kItemListenerMethods = 0x141DFD4B0, kItemListener = 0x14325CA0F;
static PaperdollListenerFn g_item_listener = nullptr;
static int g_item_requests_logged = 0;

static uintptr_t item_listener_hook(void* self, void* message) {
    void* from = field<void*>(message, 0x28);
    char* player = from && live_connection(from) ? (char*)connection_player(from) : nullptr;
    char* party = player && find_guest(player) ? party_backpack() : nullptr;
    char** own = party ? (char**)(player + *(uint32_t*)kServerPlayerExtension + 0x38) : nullptr;
    if (!own || !*own || *own == party) return g_item_listener(self, message);
    if (g_item_requests_logged++ < 40)
        log_line("backpack: a guest's item request %08x/%08x uses the party's backpack", field<uint32_t>(message, 8),
                 field<uint32_t>(message, 0xC));
    char* kept = *own;
    *own = party;
    uintptr_t result = g_item_listener(self, message);
    *own = kept;
    return result;
}

// Diagnostics (ANCHOR_TRACE, host): who writes which inventory into a stream.
typedef uintptr_t (*InventoryWriteFn)(void* inventory, void* stream);
const uintptr_t kServerInventoryWrite = 0x14334748B;
static InventoryWriteFn g_server_inventory_write = nullptr;
struct InventoryWriter {
    void* inventory;
    void* back;
};
static InventoryWriter g_inventory_writers[16];
static int g_inventory_writer_count = 0;

static uintptr_t server_inventory_write_hook(void* inventory, void* stream) {
    void* back = __builtin_return_address(0);
    bool known = false;
    for (int i = 0; i < g_inventory_writer_count && !known; i++)
        known = g_inventory_writers[i].inventory == inventory && g_inventory_writers[i].back == back;
    if (!known && g_inventory_writer_count < 16) {
        g_inventory_writers[g_inventory_writer_count++] = {inventory, back};
        uintptr_t queued = (field<uintptr_t>(inventory, 0xB8) - field<uintptr_t>(inventory, 0xB0)) / 8;
        log_line("inventory %p (%llu items, %llu queued) is written into stream %p from %p", inventory,
                 (unsigned long long)field<uint64_t>(inventory, 0x38), (unsigned long long)queued, stream, back);
        CONTEXT here = {};
        RtlCaptureContext(&here);
        log_unwound(&here);
    }
    return g_server_inventory_write(inventory, stream);
}

void watch_inventories(bool host) {
    if (!host) return;
    g_item_listener = (PaperdollListenerFn)kItemListener;
    if (((uintptr_t*)kItemListenerMethods)[0] != kItemListener || !replace_method(kItemListenerMethods, 0, (void*)item_listener_hook))
        log_line("cannot reach the item requests: a guest cannot equip from the backpack");
    if (!g_trace) return;
    g_server_inventory_write = (InventoryWriteFn)kServerInventoryWrite;
    if (((uintptr_t*)kServerInventoryMethods)[0] != kServerInventoryWrite ||
        !replace_method(kServerInventoryMethods, 0, (void*)server_inventory_write_hook))
        log_line("diagnostics: cannot watch the inventories' writes");
}

}  // namespace anchor
