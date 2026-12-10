// The journal on a guest's game: entry states, hidden entries and closed entries.

#include "journal.h"
#include "backpack.h"
#include "log.h"
#include "side_channel.h"

namespace anchor {

// The journal entries' states, sent to the guests as a Mirror.
Mirror g_journal_mirror = {kAskJournal, kJournal, {}, {}, {}, 0, 0, 0};
// The journal shows what two things say, both kept on the client's side and both filled by the
// server's journal in single player, where client and server share the process:
// - each journal entry's state (active, done and so on) is a byte in one table the game keeps for the
//   whole process: entries of 0x18 bytes from [0x142A7CBC0] to [0x142A7CBC8] (+8 the entry's name
//   hash, +0x14 the state bits), found by hash through 101 buckets at [0x142A7CBA0] (0x143F2202B).
//   The table is made from the game's data, the same in every game;
// - which entries their conditions hide: the client journal ([0x142A7CAC0]) keeps them in a tree at
//   +0x3A0 (root +0x3B0, size +0x3B8; node key +0x18 = the entry). An entry with conditions (arrays
//   at +0x10 and +0x18) shows on a client when it is not in the tree (0x143F20096, method of the
//   journal entries' classes, (entry, realm 0 client / 1 server)).
// - which entries their end conditions close: an entry's second list of conditions (+0x50) closes it,
//   and a closed quest counts as finished (0x143F1FD0C) and leaves the world map's list of a region's
//   quests (0x14348ED1D). The server evaluates the list (0x143F201C3, realm 1); a client looks the
//   entry up in a second tree of the client journal, at +0x3D0 (root +0x3E0, size +0x3E8, allocator
//   +0x3F0; node key +0x18 = the entry, compared as a pointer).
// On a guest's game every state stayed empty and no entry was hidden or closed, so its journal and world
// map listed the wrong quests (a quest the host's choices closed stayed open). The host's DLL sends all
// three, whenever they change: u32 count, then u32 hash and u32 state for each entry that has a state;
// u32 count, then the u64 key (journal_entry_key) of each hidden entry; u32 count, then the u32 id of
// each closed entry. The ids come from the game's table of journal entry objects, [0x142A7CB80] to
// [0x142A7CB88] (0x18 bytes: +0 the object, +8 its id; by id through 101 buckets at [0x142A7CB60],
// 0x143F21E83), made from the game's data and the same in every game. The guest's DLL puts the states
// in its table, every other entry empty, answers the entries' "shown on this client" from the hidden
// list, and keeps its client journal's closed tree the same as the host's, with the game's tree insert
// and erase.

GAME uintptr_t kJournalEntries = 0x142A7CBC0;
GAME uintptr_t kJournalObjects = 0x142A7CB80;
const int kJournalEntrySize = 0x18, kJournalEntryHash = 8, kJournalEntryState = 0x14;
const int kJournalObjectSize = 0x18, kJournalObjectId = 8;
const int kClientJournalHidden = 0x3A0;   // tree anchor; root +0x10, size +0x18
const int kClientJournalClosed = 0x3D0;   // tree anchor; root +0x10, size +0x18, allocator +0x20
GAME uintptr_t kJournalShown = 0x143F20096;
GAME uintptr_t kJournalShownEntries[] = {0x142070268, 0x1420702B8, 0x142070308, 0x141E222D8, 0x141ECDA38, 0x141ECDAA8};
typedef bool (*JournalShownFn)(void* entry, int realm);
static ULONGLONG g_journal_built = 0;
static uint64_t* g_journal_hidden = nullptr;  // guest: sorted keys (journal_entry_key) of the entries the host's conditions hide
static uint32_t g_journal_hidden_count = 0;
bool g_journal_hidden_ready = false;
static uint32_t* g_journal_closed = nullptr;  // guest: sorted ids of the entries the host's end conditions close
static uint32_t g_journal_closed_count = 0;
static bool g_journal_closed_ready = false;
static ULONGLONG g_journal_closed_checked = 0;

// A journal entry object's identity in every game: its title's string id (+0x28) and the first of
// its text entries' hashes (+0x30, an array with its count at -4). The object itself holds no hash.
static uint64_t journal_entry_key(const char* entry) {
    uint32_t title = *(const uint32_t*)(entry + 0x28);
    const uint32_t* texts = *(const uint32_t* const*)(entry + 0x30);
    uint32_t first = texts && texts[-1] ? texts[0] : 0;
    return ((uint64_t)title << 32) | first;
}

// Host, from the party HUD's update (the client's thread).
void build_journal() {
    ULONGLONG now = GetTickCount64();
    if (now < g_journal_built + 1000) return;
    g_journal_built = now;
    char* begin = *(char**)kJournalEntries;
    char* end = *(char**)(kJournalEntries + 8);
    char* journal = *(char**)kClientJournal;
    if (!begin || end <= begin || !journal) return;
    uint32_t count = (uint32_t)((end - begin) / kJournalEntrySize), with = 0;
    for (uint32_t i = 0; i < count; i++)
        if (*(uint8_t*)(begin + i * kJournalEntrySize + kJournalEntryState)) with++;
    char* anchor = journal + kClientJournalHidden;
    uint32_t hidden = field<uint32_t>(anchor, 0x18);
    uint32_t closed = field<uint32_t>(journal + kClientJournalClosed, 0x18);
    if (hidden > 100000 || closed > 100000) return;
    uint32_t size = 12 + with * 8 + hidden * 8 + closed * 4;
    char* data = (char*)malloc(size);
    if (!data) return;
    memcpy(data, &with, 4);
    char* at = data + 4;
    for (uint32_t i = 0; i < count; i++) {
        const char* entry = begin + i * kJournalEntrySize;
        uint32_t state = *(const uint8_t*)(entry + kJournalEntryState);
        if (!state) continue;
        memcpy(at, entry + kJournalEntryHash, 4);
        memcpy(at + 4, &state, 4);
        at += 8;
    }
    uint64_t* keys = (uint64_t*)(at + 4);
    uint32_t found = 0;
    char* stack[128];
    int depth = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && found < hidden) {
        if (node && node != anchor) {
            if (depth < 128) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        char* entry = field<char*>(node, 0x18);
        if (entry) keys[found++] = journal_entry_key(entry);
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    memcpy(at, &found, 4);
    qsort(keys, found, 8, compare_key64);
    // The closed entries, by their ids in the table of journal entry objects. The tree holds them in
    // the order of their addresses, which the search below needs.
    at = (char*)(keys + found);
    uint32_t* ids = (uint32_t*)(at + 4);
    uint32_t named = 0;
    char** entries = closed ? (char**)malloc(closed * sizeof(char*)) : nullptr;
    char* objects = *(char**)kJournalObjects;
    char* objects_end = *(char**)(kJournalObjects + 8);
    if (entries && objects && objects_end > objects) {
        uint32_t listed = tree_nodes(journal + kClientJournalClosed, entries, closed);
        for (uint32_t i = 0; i < listed; i++) entries[i] = field<char*>(entries[i], 0x18);
        for (char* row = objects; row + kJournalObjectSize <= objects_end && named < listed; row += kJournalObjectSize) {
            char* object = field<char*>(row, 0);
            if (object && bsearch(&object, entries, listed, sizeof(char*), compare_key64))
                ids[named++] = field<uint32_t>(row, kJournalObjectId);
        }
    }
    free(entries);
    memcpy(at, &named, 4);
    qsort(ids, named, 4, compare_hash_state);
    size = 12 + with * 8 + found * 8 + named * 4;
    EnterCriticalSection(&g_lock);
    bool changed = mirror_offer(g_journal_mirror, data, size);
    uint32_t version = g_journal_mirror.sending.version;
    LeaveCriticalSection(&g_lock);
    if (changed)
        log_line("journal: version %u for the guests (%u of %u entries have a state, %u hidden, %u closed)", version, with, count,
                 found, named);
}

// Guest, from the party HUD's update (the client's thread): makes the client journal's closed tree hold
// the entries that the host's closes and no others, after each version and then once a second, since a
// change of level brings a new client journal.
void sync_closed_entries(bool now) {
    ULONGLONG tick = GetTickCount64();
    if (!g_journal_closed_ready || (!now && tick < g_journal_closed_checked + 1000)) return;
    g_journal_closed_checked = tick;
    char* journal = *(char**)kClientJournal;
    char* objects = *(char**)kJournalObjects;
    char* objects_end = *(char**)(kJournalObjects + 8);
    if (!journal || !objects || objects_end <= objects) return;
    char* anchor = journal + kClientJournalClosed;
    uint32_t size = field<uint32_t>(anchor, 0x18);
    if (size > 100000) return;
    uint64_t* wanted = (uint64_t*)malloc((g_journal_closed_count + 1) * 8);
    char** nodes = (char**)malloc((size + 1) * sizeof(char*));
    if (!wanted || !nodes) {
        free(wanted);
        free(nodes);
        return;
    }
    uint32_t want = 0;
    for (char* row = objects; row + kJournalObjectSize <= objects_end && want < g_journal_closed_count; row += kJournalObjectSize) {
        uint32_t id = field<uint32_t>(row, kJournalObjectId);
        char* object = field<char*>(row, 0);
        if (object && bsearch(&id, g_journal_closed, g_journal_closed_count, 4, compare_hash_state)) wanted[want++] = (uint64_t)object;
    }
    qsort(wanted, want, 8, compare_key64);
    uint32_t listed = tree_nodes(anchor, nodes, size), removed = 0, added = 0;
    for (uint32_t i = 0; i < listed; i++) {
        uint64_t key = field<uint64_t>(nodes[i], 0x18);
        if (bsearch(&key, wanted, want, 8, compare_key64)) continue;
        field<uint32_t>(anchor, 0x18)--;
        ((void (*)(void*, void*))kTreeErase)(nodes[i], anchor);
        ((void (*)(void*, void*, size_t))kTreeFree)(anchor + 0x20, nodes[i], 0x20);
        removed++;
    }
    for (uint32_t i = 0; i < want; i++) {
        char* parent = anchor;
        char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
        bool there = false;
        while (node && node != anchor) {
            uint64_t key = field<uint64_t>(node, 0x18);
            if (key == wanted[i]) {
                there = true;
                break;
            }
            parent = node;
            node = (char*)(field<uintptr_t>(node, wanted[i] < key ? 8 : 0) & ~(uintptr_t)1);
        }
        if (there) continue;
        char* fresh = (char*)((void* (*)(void*, size_t, size_t, int, int))kTreeAllocate)(anchor + 0x20, 0x20, 8, 0, 0);
        if (!fresh) break;
        field<uint64_t>(fresh, 0x18) = wanted[i];
        int side = parent == anchor || wanted[i] < field<uint64_t>(parent, 0x18) ? 0 : 1;
        ((void (*)(void*, void*, void*, int))kTreeInsert)(fresh, parent, anchor, side);
        field<uint32_t>(anchor, 0x18)++;
        added++;
    }
    if (added || removed || now)
        log_line("journal: %u entries closed in your game, as in the host's (%u added, %u removed, %u of the host's not found)",
                 field<uint32_t>(anchor, 0x18), added, removed, g_journal_closed_count - want);
    free(wanted);
    free(nodes);
}

// Guest, from the party HUD's update (the client's thread).
void apply_journal() {
    // A snapshot waits until the game has its table of journal states (with a slow network it can
    // come while the level still loads).
    char* begin = *(char**)kJournalEntries;
    char* end = *(char**)(kJournalEntries + 8);
    if (!begin || end <= begin) return;
    EnterCriticalSection(&g_lock);
    Backpack pending = g_journal_mirror.pending;
    if (pending.ready) g_journal_mirror.pending = {};
    LeaveCriticalSection(&g_lock);
    if (!pending.ready) return;
    uint64_t with = 0, hidden = 0, closed = 0;
    if (pending.size >= 4) memcpy(&with, pending.data, 4);
    if (pending.size >= 8 + with * 8) memcpy(&hidden, pending.data + 4 + with * 8, 4);
    if (pending.size >= 12 + with * 8 + hidden * 8) memcpy(&closed, pending.data + 8 + with * 8 + hidden * 8, 4);
    if (pending.size != 12 + with * 8 + hidden * 8 + closed * 4) {
        log_line("journal: version %u from the host does not hold what it says (%u bytes): asking for it again", pending.version, pending.size);
        EnterCriticalSection(&g_lock);
        g_journal_mirror.have = 0;
        LeaveCriticalSection(&g_lock);
        free(pending.data);
        return;
    }
    uint32_t* pairs = (uint32_t*)(pending.data + 4);
    qsort(pairs, with, 8, compare_hash_state);
    uint32_t count = (uint32_t)((end - begin) / kJournalEntrySize), set = 0;
    for (uint32_t i = 0; i < count; i++) {
        char* entry = begin + i * kJournalEntrySize;
        uint32_t key = *(uint32_t*)(entry + kJournalEntryHash);
        const uint32_t* found = (const uint32_t*)bsearch(&key, pairs, with, 8, compare_hash_state);
        *(uint8_t*)(entry + kJournalEntryState) = found ? (uint8_t)found[1] : 0;
        if (found) set++;
    }
    uint64_t* keys = (uint64_t*)malloc(hidden ? hidden * 8 : 8);
    if (keys) {
        memcpy(keys, pending.data + 8 + with * 8, hidden * 8);
        free(g_journal_hidden);
        g_journal_hidden = keys;
        g_journal_hidden_count = (uint32_t)hidden;
        g_journal_hidden_ready = true;
    }
    uint32_t* ids = (uint32_t*)malloc(closed ? closed * 4 : 4);
    if (ids) {
        memcpy(ids, pending.data + 12 + with * 8 + hidden * 8, closed * 4);
        free(g_journal_closed);
        g_journal_closed = ids;
        g_journal_closed_count = (uint32_t)closed;
        g_journal_closed_ready = true;
    }
    log_line("journal: version %u in your game (%u of %u entries have a state, %u hidden, %u closed)", pending.version, set, count,
             (unsigned)hidden, (unsigned)closed);
    free(pending.data);
    sync_closed_entries(true);
}

// Guest: whether a journal entry shows on this client, from the host's hidden list.
static bool journal_shown_hook(void* entry, int realm) {
    if (g_host || realm != 0 || !g_journal_hidden_ready || !entry) return ((JournalShownFn)kJournalShown)(entry, realm);
    uint32_t* conditions = field<uint32_t*>(entry, 0x10);
    uint32_t* more = field<uint32_t*>(entry, 0x18);
    if ((!conditions || !conditions[-1]) && (!more || !more[-1])) return true;
    uint64_t key = journal_entry_key((const char*)entry);
    return !bsearch(&key, g_journal_hidden, g_journal_hidden_count, 8, compare_key64);
}

// Diagnostics (ANCHOR_TRACE): for eight seconds after a file anchor-journaltrace appears next to the
// DLL, each distinct (method, entry hash, realm, result) that the journal entries' classes answer
// (JournalEntryBase table 0x142070240 and JournalEntry table 0x1420702E0, methods 2 to 14; at most
// four arguments each), with its caller, so that the host's and a guest's answers can be compared.
struct JournalTraced {
    uintptr_t table;
    int slot;
    uintptr_t original;
};
GAME JournalTraced g_journal_traced[] = {
    {0x142070240, 2, 0}, {0x142070240, 3, 0}, {0x142070240, 4, 0}, {0x142070240, 5, 0}, {0x142070240, 6, 0},
    {0x142070240, 8, 0}, {0x1420702E0, 2, 0}, {0x1420702E0, 3, 0}, {0x1420702E0, 4, 0}, {0x1420702E0, 5, 0},
    {0x1420702E0, 6, 0}, {0x1420702E0, 8, 0}, {0x1420702E0, 9, 0}, {0x1420702E0, 10, 0}, {0x1420702E0, 11, 0},
    {0x1420702E0, 12, 0}, {0x1420702E0, 13, 0}, {0x1420702E0, 14, 0},
};
static ULONGLONG g_journal_trace_until = 0, g_journal_trace_checked = 0;
static uint64_t g_journal_trace_seen[4096];
static int g_journal_trace_seen_count = 0;
typedef uintptr_t (*JournalMethodFn)(void*, uintptr_t, uintptr_t, uintptr_t);

static void note_journal_call(int index, void* entry, uintptr_t realm, uintptr_t result, void* back) {
    if (!g_journal_trace_until || GetTickCount64() > g_journal_trace_until || !entry) return;
    uint64_t entry_key = journal_entry_key((const char*)entry);
    uint32_t hash = (uint32_t)(entry_key >> 32) ^ (uint32_t)entry_key * 2654435761u;
    uint64_t key = ((uint64_t)hash << 32) | ((uint64_t)index << 16) | ((realm & 0xFF) << 8) | (result & 0xFF);
    for (int i = 0; i < g_journal_trace_seen_count; i++)
        if (g_journal_trace_seen[i] == key) return;
    if (g_journal_trace_seen_count < 4096) g_journal_trace_seen[g_journal_trace_seen_count++] = key;
    const JournalTraced& traced = g_journal_traced[index];
    log_line("journal call: %s slot %d entry %016llx realm %d -> %d (from %p)", traced.table == g_journal_traced[6].table ? "JournalEntry" : "JournalEntryBase",
             traced.slot, (unsigned long long)entry_key, (int)realm, (int)(result & 0xFF), back);
}

template <int I>
uintptr_t journal_trace_hook(void* self, uintptr_t a, uintptr_t b, uintptr_t c) {
    uintptr_t result = ((JournalMethodFn)g_journal_traced[I].original)(self, a, b, c);
    note_journal_call(I, self, a, result, __builtin_return_address(0));
    return result;
}

template <int... I>
void install_journal_trace(std::integer_sequence<int, I...>) {
    void* hooks[] = {(void*)journal_trace_hook<I>...};
    for (int i = 0; i < (int)sizeof...(I); i++) {
        JournalTraced& traced = g_journal_traced[i];
        traced.original = ((uintptr_t*)traced.table)[traced.slot];
        if (!replace_method(traced.table, traced.slot, hooks[i])) traced.original = 0;
    }
}

void check_journal_trace() {
    ULONGLONG now = GetTickCount64();
    if (!g_trace || now < g_journal_trace_checked + 500) return;
    g_journal_trace_checked = now;
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-journaltrace", path);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(path);
    g_journal_trace_seen_count = 0;
    g_journal_trace_until = now + 8000;
    log_line("diagnostics: the journal entries' answers traced for eight seconds");
}

void watch_journal(bool host) {
    if (!host) {
        int hooked = 0;
        for (uintptr_t entry : kJournalShownEntries)
            if (*(uintptr_t*)entry == kJournalShown && replace_method(entry, 0, (void*)journal_shown_hook)) hooked++;
        if (hooked != (int)(sizeof kJournalShownEntries / sizeof *kJournalShownEntries))
            log_line("only %d of the journal entries' kinds can be told what the host's journal hides", hooked);
    }
    if (g_trace) install_journal_trace(std::make_integer_sequence<int, sizeof g_journal_traced / sizeof *g_journal_traced>());
}

}  // namespace anchor
