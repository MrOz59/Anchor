// Diagnostics (ANCHOR_TRACE): which stream manager fails to read a packet, the ghosts each side
// sends, and the fate of ghost packets.

#include "packet_trace.h"
#include "log.h"
#include "net.h"

namespace anchor {

// A connection reads each packet through its stream managers (messages, ghosts, moves...).
const uintptr_t kStreamSetMethods = 0x142001C20;  // method table of a connection's set of stream managers
const uintptr_t kStreamSetRead = 0x143C7DB3E;     // entry 1: read one packet
const int kReadSlot = 1;
const uintptr_t kReadBits = 0x14304151B;  // unsigned(stream, count)
const uintptr_t kSkipBits = 0x143041E4A;  // bool(stream, count)

const uintptr_t kGhostManagerMethods = 0x142000D50;  // the stream manager that carries ghosts
const uintptr_t kGhostManagerRead = 0x143C6F3BF;     // entry 1
const uintptr_t kGhostManagerWrite = 0x143C70F5A;    // entry 3: int(manager, stream, ...)
const int kGhostWriteSlot = 3;
// entry 2: void(manager, fate, record of a sent packet). Fate 1: delivered, so the ghosts it
// introduced are established. 0: lost, so what it carried is sent again. 2: only forgotten.
const uintptr_t kGhostManagerFate = 0x143C6D91A;
const int kGhostFateSlot = 2;
const uintptr_t kReadBool = 0x14303FB77;             // bool(stream)
const uintptr_t kReadFloat = 0x14304152B;            // float(stream)
const uintptr_t kGhostRemove = 0x143C6F92A;          // bool(manager, stream): reads one "ghost is gone" entry
const uintptr_t kGhostUpdate = 0x143C6F9FA;          // bool(manager, stream): reads one new or changed ghost
const uintptr_t kGhostFactoryMethods = 0x141E665F0;  // the client's maker of ghosts (replicated objects)
const uintptr_t kGhostFactoryCreate = 0x1439FC5E6;   // entry 0: void*(self, stream, ghost id)
const uintptr_t kGhostClassBits = 0x142A6E1C0;       // int: bits of a ghost class number in a packet
const uintptr_t kGhostClasses = 0x142A6E1C8;         // pointer to {begin, end} of {name, create} pairs
static bool g_watch_ghost_reads = false;  // the ghost stream manager is the one read_ghosts() was written for

struct ListNode {
    ListNode* next;
    ListNode* previous;
    void* item;
};

struct List {  // the head is the list's own first two fields
    ListNode* next;
    ListNode* previous;
    int count;
    int unused[3];
};

struct StreamSet {
    void** methods;
    void* unknown[2];
    List first;   // these read from the packet's bits
    List second;  // these read after the position is rounded up to a whole byte
};

struct StreamManager {
    struct Methods {
        void* destroy;
        bool (*read)(StreamManager*, void* stream);
    }* methods;
};

// The reading side of the engine's bit stream.
static unsigned stream_bits(const void* stream) { return *(const uint32_t*)((const char*)stream + 0x18); }
static unsigned stream_position(const void* stream) { return *(const uint32_t*)((const char*)stream + 0x38); }

// Bits are stored first-to-last from each byte's highest bit.
static unsigned peek_bits(const void* stream, unsigned position, unsigned count) {
    const uint8_t* data = *(const uint8_t* const*)((const char*)stream + 0x10);
    unsigned value = 0;
    for (unsigned i = position; i < position + count; i++) value = value << 1 | (data[i / 8] >> (7 - i % 8) & 1);
    return value;
}

static void log_bits(const void* stream, unsigned from, unsigned to) {
    char text[1100];
    unsigned used = 0;
    if (to > stream_bits(stream)) to = stream_bits(stream);
    for (unsigned i = from; i < to && used < sizeof text - 2; i++) {
        if (i > from && (i - from) % 8 == 0) text[used++] = ' ';
        text[used++] = '0' + peek_bits(stream, i, 1);
    }
    text[used] = 0;
    log_line("    bits from %u: %s", from, text);
}

typedef void* (*CreateGhostFn)(void* self, void* stream, unsigned id);
static CreateGhostFn g_create_ghost = nullptr;
static int g_ghosts_logged = 0;

static void* create_ghost_hook(void* self, void* stream, unsigned id) {
    unsigned from = stream_position(stream);
    unsigned number = peek_bits(stream, from, *(const int*)kGhostClassBits);
    struct Class {
        const char* name;
        void* create;
    };
    struct Classes {
        Class* begin;
        Class* end;
    }* classes = *(Classes**)kGhostClasses;
    const char* name = number < (unsigned)(classes->end - classes->begin) ? classes->begin[number].name : "?";
    void* ghost = g_create_ghost(self, stream, id);
    EnterCriticalSection(&g_lock);
    if (!ghost || g_ghosts_logged++ < g_trace)
        log_line("ghost %u of class %u (%s): %s, bits %u to %u", id, number, name, ghost ? "made" : "NOT MADE", from,
                 stream_position(stream));
    LeaveCriticalSection(&g_lock);
    return ghost;
}

// The ghost stream manager, as far as its reading of a packet goes.
struct GhostManager {
    void** methods;
    char unknown1[0x260];
    struct Before {
        struct Methods {
            void* unknown;
            void (*read)(Before*, void* stream);
        }* methods;
    }* before;  // +0x268: reads what precedes the new and changed ghosts
    void* factory;
    struct Clock {
        struct Methods {
            void (*set)(Clock*, float);
        }* methods;
    }* clock;       // +0x278
    void** ghosts;  // +0x280: by ghost number
    char unknown2[0x78];
    float time;  // +0x300
    char unknown3[0x24];
    int number_bits;  // +0x328
    char unknown4[0x1C];
    int packets;     // +0x348
    unsigned flags;  // +0x34C
};

static_assert(offsetof(GhostManager, before) == 0x268 && offsetof(GhostManager, ghosts) == 0x280 &&
              offsetof(GhostManager, time) == 0x300 && offsetof(GhostManager, number_bits) == 0x328 &&
              offsetof(GhostManager, flags) == 0x34C, "layout of the ghost stream manager");

static int g_ghost_packets = 0;

// Does what the game's routine at kGhostManagerRead does, and logs each entry of the first packets
// and of a packet that fails.
static bool read_ghosts(GhostManager* manager, void* stream) {
    bool (*read_bool)(void*) = (bool (*)(void*))kReadBool;
    unsigned (*read_bits)(void*, unsigned) = (unsigned (*)(void*, unsigned))kReadBits;
    bool (*remove)(GhostManager*, void*) = (bool (*)(GhostManager*, void*))kGhostRemove;
    bool (*update)(GhostManager*, void*) = (bool (*)(GhostManager*, void*))kGhostUpdate;
    bool verbose = g_ghost_packets++ < 3;

    unsigned start = stream_position(stream);
    manager->time = read_bool(stream) ? ((float (*)(void*))kReadFloat)(stream) : 0.0f;
    if (manager->clock) manager->clock->methods->set(manager->clock, manager->time);
    manager->flags = (manager->flags & ~2u) | (read_bits(stream, 1) & 1) << 1;
    unsigned count = read_bits(stream, manager->number_bits);
    if (verbose)
        log_line("ghost packet: time %f, flag %u, %u entries, header bits %u to %u, stream methods %p", manager->time,
                 manager->flags >> 1 & 1, count, start, stream_position(stream), *(void**)stream);
    unsigned done = 0;
    bool ok = true, updates = false;
    while (ok && done < count) {
        unsigned from = stream_position(stream);
        if (!updates && !read_bool(stream)) {
            updates = true;
            manager->before->methods->read(manager->before, stream);
            if (verbose) log_line("  before the new and changed ghosts: bits %u to %u", from, stream_position(stream));
            from = stream_position(stream);
        }
        unsigned at = updates ? from : from + 1;
        unsigned number = peek_bits(stream, at, manager->number_bits);
        unsigned is_new = updates ? peek_bits(stream, at + manager->number_bits, 1) : 0;
        bool known = manager->ghosts[number] != nullptr;
        ok = updates ? update(manager, stream) : remove(manager, stream);
        if (verbose || !ok)
            log_line("  entry %u: %s ghost %u (%s here), bits %u to %u, %s", done, !updates ? "remove" : is_new ? "new" : "change",
                     number, known ? "known" : "not known", from, stream_position(stream), ok ? "ok" : "FAILED");
        done++;
    }
    if (ok) manager->packets++;
    return ok;
}

// What one side keeps about a ghost it sends to the other side.
struct GhostInfo {
    void* unknown1;
    void* ghost;
    char unknown2[0x10];
    uint16_t number;  // +0x20
    char unknown3[0x46];
    int state;  // +0x68: 2 when the other side has it
};
static_assert(offsetof(GhostInfo, number) == 0x20 && offsetof(GhostInfo, state) == 0x68, "layout of a ghost's record");

struct PointerVector {
    void** begin;
    void** end;
    int count() const { return (int)(end - begin); }
};

typedef uintptr_t (*WriteGhostsFn)(void* manager, void* stream, void* a3, void* a4);
static WriteGhostsFn g_write_ghosts = nullptr;
struct Watched {
    void* manager;
    int logged;
} g_watched[8];
static int g_watched_next = 0;

static void log_ghost_records(const char* when, void* manager) {
    PointerVector* waiting = (PointerVector*)((char*)manager + 0x1C8);
    PointerVector* records = (PointerVector*)((char*)manager + 0x1E8);
    char text[900];
    int used = 0;
    for (int i = 0; i < records->count() && i < 40; i++) {
        GhostInfo* info = (GhostInfo*)records->begin[i];
        used += snprintf(text + used, sizeof text - used, "%u:%d ", info->number, info->state);
    }
    text[used] = 0;
    log_line("  %s: %d ghosts waiting, %d records (number:state) %s", when, waiting->count(), records->count(), text);
}

// Logs what a side sends, for the first packets of each connection that carry ghosts.
static uintptr_t write_ghosts_hook(void* manager, void* stream, void* a3, void* a4) {
    PointerVector* waiting = (PointerVector*)((char*)manager + 0x1C8);
    PointerVector* records = (PointerVector*)((char*)manager + 0x1E8);
    Watched* watched = nullptr;
    for (Watched& one : g_watched)
        if (one.manager == manager) watched = &one;
    if (!watched) {
        watched = &g_watched[g_watched_next++ % 8];
        *watched = {manager, 0};
    }
    // A manager with nothing to send is a new one: the address of an old one can be used again.
    if (!waiting->count() && !records->count()) watched->logged = 0;
    unsigned from = *(uint32_t*)((char*)stream + 0x1C);
    char before[64];
    snprintf(before, sizeof before, "%d waiting, %d records", waiting->count(), records->count());
    uintptr_t result = g_write_ghosts(manager, stream, a3, a4);
    unsigned to = *(uint32_t*)((char*)stream + 0x1C);
    if (watched->logged < 8 && (to > from + 15 || result != 3) && (waiting->count() || records->count())) {
        watched->logged++;
        log_line("ghost manager %p wrote bits %u to %u, result %d; before: %s", manager, from, to, (int)result, before);
        log_ghost_records("after", manager);
    }
    return result;
}

typedef void (*FateFn)(void* manager, int fate, void* record);
static FateFn g_fate = nullptr;
struct Fates {
    void* manager;
    unsigned count[4];
    unsigned reported[4];
} g_fates[8];
static int g_fates_next = 0;
static ULONGLONG g_last_report = 0;

static void report_fates();

static void fate_hook(void* manager, int fate, void* record) {
    EnterCriticalSection(&g_lock);
    Fates* fates = nullptr;
    for (Fates& one : g_fates)
        if (one.manager == manager) fates = &one;
    if (!fates) {
        fates = &g_fates[g_fates_next++ % 8];
        *fates = {manager, {}, {}};
    }
    fates->count[fate >= 0 && fate < 3 ? fate : 3]++;
    report_fates();
    LeaveCriticalSection(&g_lock);
    g_fate(manager, fate, record);
}

// Call with g_lock held. Every 10 seconds: datagrams through each UDP port, and the fate of the
// packets each ghost manager sent.
static void report_fates() {
    ULONGLONG now = GetTickCount64();
    if (now - g_last_report < 10000) return;
    g_last_report = now;
    for (int i = 0; i < g_twin_count; i++) {
        Twin& twin = g_twins[i];
        log_line("UDP port %d since the last report: %u datagrams sent (largest %u bytes, %u in IP fragments), %u received", twin.port,
                 twin.sent - twin.reported_sent, twin.largest, twin.fragmented, twin.received - twin.reported_received);
        twin.reported_sent = twin.sent;
        twin.reported_received = twin.received;
        twin.largest = twin.fragmented = 0;
    }
    for (Fates& one : g_fates) {
        if (!one.manager || !memcmp(one.count, one.reported, sizeof one.count)) continue;
        log_line("ghost manager %p, packets since the last report: %u delivered, %u lost, %u forgotten, %u other",
                 one.manager, one.count[1] - one.reported[1], one.count[0] - one.reported[0],
                 one.count[2] - one.reported[2], one.count[3] - one.reported[3]);
        memcpy(one.reported, one.count, sizeof one.count);
    }
}

// Does what the game's own routine does, and reports the packet when it is not read to its end:
// that is when the game drops the connection with reason 6.
static bool read_set_hook(StreamSet* set, void* stream) {
    struct Step {
        void* methods;
        unsigned from, to;
        bool ok;
    } steps[32];
    int used = 0, index = 0;
    bool ok = true;
    unsigned start = stream_position(stream);
    unsigned mask = ((unsigned (*)(void*, unsigned))kReadBits)(stream, set->first.count + set->second.count);
    for (int pass = 0; pass < 2 && ok; pass++) {
        List* list = pass ? &set->second : &set->first;
        if (pass && (stream_position(stream) & 7)) ((bool (*)(void*, unsigned))kSkipBits)(stream, -stream_position(stream) & 7);
        for (ListNode* node = list->next; node != (ListNode*)list && ok; node = node->next, index++) {
            if (!(mask >> (index & 31) & 1)) continue;
            StreamManager* manager = (StreamManager*)node->item;
            unsigned from = stream_position(stream);
            if (g_watch_ghost_reads && (uintptr_t)manager->methods == kGhostManagerMethods) {
                ok = read_ghosts((GhostManager*)manager, stream);
            } else {
                ok = manager->methods->read(manager, stream);
            }
            if (used < 32) steps[used++] = {(void*)manager->methods, from, stream_position(stream), ok};
        }
    }
    if (!ok || stream_position(stream) != stream_bits(stream)) {
        EnterCriticalSection(&g_lock);
        if (g_bad_reads++ < 20) {
            log_line("packet not read to its end: %u bits, started at %u, stopped at %u; %d + %d stream managers, mask %x",
                     stream_bits(stream), start, stream_position(stream), set->first.count, set->second.count, mask);
            for (int i = 0; i < used; i++) {
                log_line("  stream manager with method table %p: bits %u to %u, %s", steps[i].methods, steps[i].from,
                         steps[i].to, steps[i].ok ? "ok" : "FAILED");
                if (!steps[i].ok) log_bits(stream, steps[i].from, steps[i].to + 256);
            }
        }
        LeaveCriticalSection(&g_lock);
    }
    return ok;
}

// Setup, with ANCHOR_TRACE: the reading and writing of packets, and the making of ghosts.
void install_packet_trace() {
    if ((uintptr_t)((void**)kStreamSetMethods)[kReadSlot] != kStreamSetRead ||
        !replace_method(kStreamSetMethods, kReadSlot, (void*)read_set_hook))
        log_line("cannot watch the reading of packets");
    g_watch_ghost_reads = (uintptr_t)((void**)kGhostManagerMethods)[1] == kGhostManagerRead;
    g_fate = (FateFn)kGhostManagerFate;
    if ((uintptr_t)((void**)kGhostManagerMethods)[kGhostFateSlot] != kGhostManagerFate ||
        !replace_method(kGhostManagerMethods, kGhostFateSlot, (void*)fate_hook))
        log_line("cannot watch the fate of ghost packets");
    g_write_ghosts = (WriteGhostsFn)kGhostManagerWrite;
    if ((uintptr_t)((void**)kGhostManagerMethods)[kGhostWriteSlot] != kGhostManagerWrite ||
        !replace_method(kGhostManagerMethods, kGhostWriteSlot, (void*)write_ghosts_hook))
        log_line("cannot watch the writing of ghosts");
    g_create_ghost = (CreateGhostFn)kGhostFactoryCreate;
    if ((uintptr_t)((void**)kGhostFactoryMethods)[0] != kGhostFactoryCreate ||
        !replace_method(kGhostFactoryMethods, 0, (void*)create_ghost_hook))
        log_line("cannot watch the making of ghosts");
}

}  // namespace anchor
