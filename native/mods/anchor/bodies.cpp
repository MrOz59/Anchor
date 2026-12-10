// Host: guests' own characters as party members (bodies, builds, the party spawners), and
// experiments with them.

#include "bodies.h"
#include "secure.h"
#include "characters.h"
#include "log.h"
#include "net.h"
#include "party.h"
#include "rules.h"
#include "side_channel.h"

namespace anchor {

const int kManagerReconcile = 0x1A8;
const int kManagerCache = 0x790;       // the members' builds kept while they have no character: a tree by member id
const int kManagerCacheRoot = 0x7B8;   // its root node (low bit: colour)
GAME uintptr_t kCacheErase = 0x14338C289;  // (cache, member id): removes that member's build
GAME uintptr_t kBuildStore = 0x14338D384;  // (cache, member id, creature): serializes the creature's build into the cache
GAME uintptr_t kCacheSlot = 0x14337EA35;   // (cache + 0x10, &member id): the entry's value, made when missing
GAME uintptr_t kArenaAllocate = 0x142FDE7E7;  // (arena, size, alignment)
GAME uintptr_t kBuildBigEndian = 0x142959898;  // byte: the cache's buffers are big-endian
struct CachedBuild {
    uint32_t size;
    uint32_t spare;
    char* buffer;
    uint64_t big_endian;
};

// The member cache's entry for a key, or null (without making one). EASTL tree: header at manager
// +0x7A8 (root +0x10, low bit colour); node: right +0, left +8, key +0x18, value +0x20.
static CachedBuild* find_cached(char* manager, uint32_t key) {
    char* node = (char*)(field<uintptr_t>(manager, kManagerCacheRoot) & ~(uintptr_t)1);
    for (int depth = 0; node && depth < 64; depth++) {
        int at = field<int>(node, 0x18);
        if ((int)key == at) return (CachedBuild*)(node + 0x20);
        node = (char*)(field<uintptr_t>(node, (int)key < at ? 8 : 0) & ~(uintptr_t)1);
    }
    return nullptr;
}
Body g_bodies[kBodies];
static bool g_body_takes_companion_build = false;  // experiment (ANCHOR_BODY_BUILD=companion): the body gets the companion's build
bool g_body_build_from_file = false;        // experiment (ANCHOR_BODY_BUILD=file): the body gets anchor-build.bin

// Experiment: a build from anchor-build.bin next to the DLL (as ANCHOR_DUMP_BUILD writes one).
void load_debug_build(Body& body) {
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-build.bin", path);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD size = GetFileSize(file, nullptr), got = 0;
    char* data = size && size < (1 << 20) ? (char*)malloc(size) : nullptr;
    if (data && ReadFile(file, data, size, &got, nullptr) && got == size) {
        body.build = data;
        body.build_size = size;
        log_line("experiment: the guest's body will get the build in anchor-build.bin (%lu bytes)", size);
    } else {
        free(data);
    }
    CloseHandle(file);
}

// A creature's build, serialized the way the party keeps a member's (FB save archive): written to the
// member cache under a spare key, copied out, and removed. Call on the server's thread.
bool copy_build(char* party, void* creature, Blob& out) {
    const int key = 0x7777;
    ((void (*)(void*, int, void*))kBuildStore)(party + kManagerCache, key, creature);
    int id = key;
    CachedBuild* build = (CachedBuild*)((void* (*)(void*, int*))kCacheSlot)(party + kManagerCache + 0x10, &id);
    char* data = build && build->buffer && build->size && build->size <= kFaceMax ? (char*)malloc(build->size) : nullptr;
    if (data) memcpy(data, build->buffer, build->size);
    uint32_t size = data ? build->size : 0;
    ((bool (*)(void*, int))kCacheErase)(party + kManagerCache, key);
    if (!data) return false;
    free(out.data);
    out = {};
    out.data = data;
    out.size = size;
    out.ready = true;
    return true;
}

void* member_creature(char* party, uint32_t member) {
    Vector& slots = field<Vector>(party, kSlots);
    for (char* at = slots.begin; at + kSlotSize <= slots.end; at += kSlotSize)
        if (field<uint32_t>(at, kSlotId) == member && field<uint32_t>(at, kSlotState) == 3) return slot_character(at);
    return nullptr;
}

uint32_t build_key(const CustomCharacter& character) {
    return 0x4000 | (character.more[1] & 0x3FFF);  // far above every member id of the campaign
}

void ask_new_look(char* party, char* slot) {
    field<int>(slot, kSlotWantedLook) = field<int>(slot, kSlotLook) ^ 0x7F000000;
    field<uint8_t>(party, kManagerReconcile) = 1;
}

// A slot whose guest left is made again as its companion: for the one update in which the party takes
// the guest's character away, the slot's member id is the guest character's build key, so that its
// build is kept under that key (the different member id is also what makes the party do it).
void bodies_before_update(char* party, char** leaving) {
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        int index = field<int>(slot, kSlotIndex);
        if (index < 0 || index >= kBodies || !g_bodies[index].leave) continue;
        Body& body = g_bodies[index];
        body.leave = false;
        if (field<uint32_t>(slot, kSlotId) != body.member || field<uint32_t>(slot, kSlotState) != 3) {
            log_line("party member %u (slot %d) cannot be made itself again now: state %u", body.member, index, field<uint32_t>(slot, kSlotState));
            memset(&body, 0, sizeof body);
            continue;
        }
        body.leaving = true;
        field<uint32_t>(slot, kSlotId) = body.cache_id;
        field<uint8_t>(party, kManagerReconcile) = 1;
        leaving[index] = slot;
    }
}

// Host: a guest character's build as it is now in this campaign (level, experience, abilities, what it
// wears), kept with the character on disk, so that it comes back with it next time.
static void keep_body_build(Body& body, const char* data, uint32_t size, const char* when) {
    if (!data || !size || size > kFaceMax) return;
    EnterCriticalSection(&g_lock);
    GuestCharacter* own = body.own;
    bool changed = false;
    if (own && same_character(own->character, body.character) && own->face.ready) {
        changed = own->build.size != size || !own->build.data || memcmp(own->build.data, data, size) != 0;
        char* copy = changed ? (char*)malloc(size) : nullptr;
        if (copy) {
            memcpy(copy, data, size);
            free(own->build.data);
            own->build.data = copy;
            own->build.size = size;
            own->build.ready = true;
            store_guest_character(*own);
        }
    }
    LeaveCriticalSection(&g_lock);
    if (changed) log_line("%s's build (%u bytes) kept %s", body.character.name, size, when);
}

void bodies_after_update(char* party, char** leaving) {
    for (int i = 0; i < kBodies; i++) {
        if (!leaving[i]) continue;
        if (field<uint32_t>(leaving[i], kSlotId) == g_bodies[i].cache_id) field<uint32_t>(leaving[i], kSlotId) = g_bodies[i].member;
        // The guest character's build was kept under its key: it stays in the member cache, so that the
        // host's saves carry it, and goes to the guest's file too.
        CachedBuild* build = find_cached(party, g_bodies[i].cache_id);
        if (build && build->buffer) keep_body_build(g_bodies[i], build->buffer, build->size, "as the guest left");
    }
}

// Host: every minute, the build of each guest character in the party, kept the same way, so that a
// host that quits or crashes loses at most a minute of it.
static ULONGLONG g_bodies_kept = 0;

// Host: a save made while a guest's character wore a companion's slot records that slot's character as
// made from the Inquisitor's blueprint (its spawner keeps the blueprint it last used, and a loaded
// save spawns from it without asking the party again). Loaded, the companion comes back with its own
// build on the Inquisitor's body. The character's data (+0x30) names the party member its blueprint
// is for (+0x140): a companion's slot whose character is not its own is made again, which asks the
// party for the blueprint. At most twice for a slot in five minutes, should the names ever differ.
const int kCreatureData = 0x30;
const int kDataPartyMember = 0x140;
static ULONGLONG g_repaired_at[kBodies];
static int g_repairs[kBodies];

void repair_companions(char* party) {
    ULONGLONG now = GetTickCount64();
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        int index = field<int>(slot, kSlotIndex);
        uint32_t member = field<uint32_t>(slot, kSlotId);
        if (index < 0 || index >= kBodies || member == kInquisitorMember || member == 0xFFFFFFFF) continue;
        if (field<uint32_t>(slot, kSlotState) != 3 || g_bodies[index].wanted || g_bodies[index].leaving) continue;
        char* creature = (char*)slot_character(slot);
        char* data = creature ? field<char*>(creature, kCreatureData) : nullptr;
        if (!data || field<uint32_t>(data, kDataPartyMember) == member) continue;
        if (now < g_repaired_at[index] + 300000 && g_repairs[index] >= 2) continue;
        if (now >= g_repaired_at[index] + 300000) g_repairs[index] = 0;
        if (now < g_repaired_at[index] + 10000) continue;  // the last one is still being made
        g_repaired_at[index] = now;
        g_repairs[index]++;
        log_line("party member %u (slot %d) came back as another member's character (%u): it is made again", member, index,
                 field<uint32_t>(data, kDataPartyMember));
        ask_new_look(party, slot);
    }
}

// Host: every 5 seconds, each guest character's build is put in the member cache under its own key
// (in place of the one there), so that a save of the host, whenever it comes, carries it as it is.
static ULONGLONG g_bodies_cached = 0;

static void cache_bodies(char* party) {
    ULONGLONG now = GetTickCount64();
    if (now < g_bodies_cached + 5000) return;
    g_bodies_cached = now;
    for (int i = 0; i < kBodies; i++) {
        Body& body = g_bodies[i];
        if (!body.wanted || !body.worn || body.leave || body.leaving) continue;
        void* creature = member_creature(party, body.member);
        if (!creature) continue;
        ((bool (*)(void*, int))kCacheErase)(party + kManagerCache, (int)body.cache_id);
        ((void (*)(void*, int, void*))kBuildStore)(party + kManagerCache, (int)body.cache_id, creature);
    }
}

void keep_bodies(char* party) {
    cache_bodies(party);
    ULONGLONG now = GetTickCount64();
    if (now < g_bodies_kept + 60000) return;
    g_bodies_kept = now;
    for (int i = 0; i < kBodies; i++) {
        Body& body = g_bodies[i];
        if (!body.wanted || !body.worn || body.leave || body.leaving) continue;
        void* creature = member_creature(party, body.member);
        Blob build = {};
        if (creature && copy_build(party, creature, build)) keep_body_build(body, build.data, build.size, "while playing");
        free(build.data);
    }
}

// Host: tells every guest, every two seconds, which slots wear guests' characters.
static ULONGLONG g_wears_sent = 0;

void announce_bodies() {
    ULONGLONG now = GetTickCount64();
    if (now < g_wears_sent + 2000) return;
    g_wears_sent = now;
    char datagram[9 + sizeof(Wears)];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kWears;
    Wears wears = {};
    for (int i = 0; i < kBodies; i++) {
        if (!g_bodies[i].worn || !g_bodies[i].wanted) continue;
        WornFace& face = wears.faces[wears.count++];
        face.index = i;
        face.head_id = g_bodies[i].head_id;
        memcpy(face.character, g_bodies[i].character.more + 1, sizeof face.character);
    }
    memcpy(datagram + 9, &wears, sizeof wears);
    for (int i = 0; i < g_guest_count; i++) {
        if (g_guests[i].stage == kReturned) continue;
        void* connection = connection_of(g_guests[i].player);
        if (!connection) continue;
        sockaddr_in peer = field<sockaddr_in>(connection, kConnectionPeer);
        EnterCriticalSection(&g_lock);
        SOCKET udp = find_twin(g_port);
        if (udp != INVALID_SOCKET) send_sealed(udp, datagram, sizeof datagram, peer);
        LeaveCriticalSection(&g_lock);
    }
}
static bool g_respawn_companions = false;
static ULONGLONG g_respawn_companions_at = 0;

void respawn_companions(char* party) {
    if (!g_respawn_companions || g_respawn_companions_at == 1) return;
    if (!guests_playing()) return;
    ULONGLONG now = GetTickCount64();
    if (!g_respawn_companions_at) g_respawn_companions_at = now + 10000;
    if (now < g_respawn_companions_at) return;
    g_respawn_companions_at = 1;
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        int index = field<int>(slot, kSlotIndex);
        if (index < 0 || index >= kBodies || g_bodies[index].wanted || field<uint32_t>(slot, kSlotState) != 3) continue;
        void* character = slot_character(slot);
        void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
        if (!driver || !field<uint8_t>(driver, kPlayerIsAi)) continue;
        ask_new_look(party, slot);
        log_line("experiment: party member %u (slot %d) is made again", field<uint32_t>(slot, kSlotId), index);
    }
}

// Experiment (ANCHOR_RESPAWN_HOST=1): 5 seconds after a guest plays, the host's own character is made
// again and given back to the host, to see whether the guest then sees it move.
static bool g_respawn_host = false;
static int g_respawn_host_stage = 0;  // 0 waiting, 1 asked, 2 given back
static ULONGLONG g_respawn_host_at = 0;
static void* g_respawn_host_old = nullptr;

void respawn_host_character(char* party) {
    if (!g_respawn_host || g_respawn_host_stage == 2 || !guests_playing()) return;
    void* players = field<void*>(server_globals(), 0x60);
    void* host = players ? ((void* (*)(void*))kFirstHuman)(players) : nullptr;
    Vector& slots = field<Vector>(party, kSlots);
    char* slot = nullptr;
    for (char* at = slots.begin; at + kSlotSize <= slots.end && !slot; at += kSlotSize)
        if (field<uint32_t>(at, kSlotId) == kInquisitorMember) slot = at;
    if (!host || !slot) return;
    ULONGLONG now = GetTickCount64();
    void* character = slot_character(slot);
    if (g_respawn_host_stage == 0) {
        if (!g_respawn_host_at) g_respawn_host_at = now + 5000;
        if (now < g_respawn_host_at || field<uint32_t>(slot, kSlotState) != 3) return;
        g_respawn_host_old = character;
        g_respawn_host_stage = 1;
        ask_new_look(party, slot);
        log_line("experiment: the host's character is made again");
        return;
    }
    if (field<uint32_t>(slot, kSlotState) != 3 || !character || character == g_respawn_host_old) return;
    void* driver = field<void*>(character, kCharacterPlayer);
    log_line("experiment: the host's new character %p is driven by %p (%s)", character, driver,
             driver == host ? "the host" : driver && field<uint8_t>(driver, kPlayerIsAi) ? "the AI" : "someone else");
    if (driver != host) {
        bool given = ((bool (*)(void*, void*, void*, bool))kAssignMember)(party, host, slot, true);
        log_line("experiment: given back to the host: %s", given ? "yes" : "no");
    }
    void* connection = connection_of(host);
    send_selected(connection, true, kInquisitorMember);
    g_respawn_host_stage = 2;
}

// Experiment (ANCHOR_DUMP_BUILD=1): 10 seconds after the party is in, the Inquisitor's build is
// written to anchor-build.bin next to the DLL.
static bool g_dump_build = false;
static ULONGLONG g_dump_build_at = 0;

void dump_build(char* party) {
    if (!g_dump_build || g_dump_build_at == 1) return;
    ULONGLONG now = GetTickCount64();
    if (!g_have_character) return;  // a save is loaded
    if (!g_dump_build_at) {
        g_dump_build_at = now + 10000;
        log_line("experiment: the Inquisitor's build is dumped in 10 seconds");
    }
    if (now < g_dump_build_at) return;
    g_dump_build_at = 1;
    void* creature = member_creature(party, kInquisitorMember);
    Blob build = {};
    if (!creature || !copy_build(party, creature, build)) {
        log_line("experiment: no Inquisitor in the party to dump");
        g_dump_build_at = 0;
        return;
    }
    log_line("experiment: the Inquisitor's build: %u bytes", build.size);
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-build.bin", path);
    write_whole(path, build.data, build.size);
    free(build.data);
}

// Setup, on the host: the experiments with the guests' bodies and the companions.
void install_bodies() {
    char body_build[32] = "";
    GetEnvironmentVariableA("ANCHOR_BODY_BUILD", body_build, sizeof body_build);
    g_body_takes_companion_build = strcmp(body_build, "companion") == 0;
    g_body_build_from_file = strcmp(body_build, "file") == 0;
    char respawn[8] = "";
    g_respawn_companions = GetEnvironmentVariableA("ANCHOR_RESPAWN_COMPANIONS", respawn, sizeof respawn) && respawn[0] == '1';
    g_respawn_host = GetEnvironmentVariableA("ANCHOR_RESPAWN_HOST", respawn, sizeof respawn) && respawn[0] == '1';
    g_dump_build = GetEnvironmentVariableA("ANCHOR_DUMP_BUILD", respawn, sizeof respawn) && respawn[0] == '1';
}

// The level's party spawners (ServerBWPartyCharacterSpawnerEntity) make the members' characters. On
// "query" one asks the party manager for its slot's member and, for the Inquisitor (member 0) only, the
// character creator's class, gender and race (from the server's creator holder at manager +0x818), and
// publishes them to the graph, whose blueprint query picks the character's blueprint from them; on
// "spawn" it makes the character, on "spawned" it gives it to the slot (and the slot's member's build,
// from the party's member cache, to the character). A slot that wears a guest's body (see Body) is
// queried as if it were the Inquisitor's with the guest's choices, which picks the Inquisitor's blueprint
// for them, and is given the build kept under the guest character's own cache key.
GAME uintptr_t kSpawnerMethods = 0x141E450E0;
const int kSpawnerEventSlot = 5;
GAME uintptr_t kSpawnerEvent = 0x143366F08;
const uint32_t kSpawnerQuery = 0x99E9ED88, kSpawnerSpawn = 0x0DC320DE, kSpawnerSpawned = 0xC2311CDE, kSpawnerUnspawn = 0x4AFB2385;
GAME uintptr_t kPropertyOf = 0x144B1C0AA;      // (entity data): its FixedIndex property
const int kManagerCreatorHolder = 0x818;
static EntityEventFn2 g_spawner_event = nullptr;
static int g_spawner_logged = 0;
static int spawner_fixed_index(void* entity) {
    void* graph = field<void*>(entity, 0x20);
    void* data = field<void*>(entity, 0x28);
    if (!graph || !data) return -1;
    alignas(16) uint64_t context[4] = {};
    ((void (*)(void*, void*))kPropertyContext)(graph, context);
    alignas(16) uint64_t property[2] = {};
    void* got = ((void* (*)(void*, void*, void*))kPropertyOf)(data, property, context);
    int* value = got ? ((int* (*)(void*, void*))kPropertyValue)(got, (void*)kInt32Type) : nullptr;
    return value ? *value : -1;
}

static int spawner_output(void* entity, int offset) {
    void** cell = field<void**>(entity, offset);
    uintptr_t value = cell ? (uintptr_t)*cell & ~(uintptr_t)3 : 0;
    return value ? *(int*)value : -99;
}

// A hub's slot that a guest's character leaves goes back to how the hub keeps it: no member, no fixed
// index, nobody asked for.
static void empty_hub_slot(char* slot) {
    field<uint32_t>(slot, kSlotState) = 0;
    field<uint32_t>(slot, kSlotWantedState) = 0;
    field<int>(slot, kSlotId) = -1;
    field<int>(slot, kSlotWantedId) = -1;
    field<int>(slot, kSlotIndex) = -1;
    field<int>(slot, kSlotLook) = -1;
    field<int>(slot, kSlotWantedLook) = -1;
}

static uintptr_t spawner_event_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    bool known = id == kSpawnerQuery || id == kSpawnerSpawn || id == kSpawnerSpawned || id == kSpawnerUnspawn;
    if (!known) return g_spawner_event(entity, event);
    int index = spawner_fixed_index(entity);
    char* manager = (char*)((void* (*)())kPartyManager)();
    char* slot = manager && index >= 0 ? (char*)((void* (*)(void*, int))kSlotByIndex)(manager, index) : nullptr;
    int member = slot ? field<int>(slot, kSlotId) : -1;
    Body* body = slot && index < kBodies && (g_bodies[index].wanted || g_bodies[index].leaving) ? &g_bodies[index] : nullptr;
    // A guest's character leaves a hub's slot: the party takes it away and asks for the companion again,
    // which a hub has no place for. The asking stops here, and the slot is emptied.
    if (body && body->hub && body->leaving && (id == kSpawnerQuery || id == kSpawnerSpawn)) {
        list_member(manager, slot, false);
        empty_hub_slot(slot);
        log_line("hub: slot %d is empty again, as the hub keeps it (%s's character left)", index, body->character.name);
        free(body->build);
        memset(body, 0, sizeof *body);
        return 0;
    }
    char* holder = manager ? field<char*>(manager, kManagerCreatorHolder) : nullptr;
    bool as_guest = body && body->wanted && id == kSpawnerQuery && holder;
    bool own_build = body && body->wanted && id == kSpawnerSpawned && !g_body_takes_companion_build;
    int saved[3] = {};
    if (as_guest) {
        saved[0] = field<int>(holder, 0x08), saved[1] = field<int>(holder, 0x14), saved[2] = field<int>(holder, 0x18);
        field<int>(slot, kSlotId) = (int)kInquisitorMember;
        field<int>(holder, 0x08) = (int)body->character.values[0];
        field<int>(holder, 0x14) = (int)body->character.values[3];
        field<int>(holder, 0x18) = (int)body->character.values[4];
    }
    // Registering the new character looks up, applies and removes the build that the member cache keeps
    // for the slot's member. The guest character's build, when there is one, is put there for that
    // moment, and the companion's own build given back after; without one, the tree looks empty, and
    // the character keeps what its blueprint gives it.
    CachedBuild companion = {};
    bool swapped = false;
    // The guest character's build as the host's campaign keeps it: in the party's member cache under the
    // character's own key, which every save of the host carries (see keep_bodies), so that loading a
    // save brings the guest's character back as it was then. Without one (the character is new to this
    // campaign, or the save is older), the build the guest's file brought.
    const char* build_data = body ? body->build : nullptr;
    uint32_t build_size = body ? body->build_size : 0;
    bool from_save = false;
    if (own_build) {
        CachedBuild* kept = find_cached(manager, body->cache_id);
        if (kept && kept->buffer && kept->size && kept->size <= kFaceMax) {
            build_data = kept->buffer;
            build_size = kept->size;
            from_save = true;
        }
    }
    if (own_build && build_data) {
        int key = member;
        CachedBuild* entry = (CachedBuild*)((void* (*)(void*, int*))kCacheSlot)(manager + kManagerCache + 0x10, &key);
        void* arena = field<void*>(manager + kManagerCache, 8);
        char* copy = entry && arena ? (char*)((void* (*)(void*, size_t, size_t))kArenaAllocate)(arena, build_size, 0x10) : nullptr;
        if (copy) {
            companion = *entry;
            memcpy(copy, build_data, build_size);
            entry->size = build_size;
            entry->buffer = copy;
            entry->big_endian = *(uint8_t*)kBuildBigEndian;
            swapped = true;
        }
    }
    uint64_t* cache_root = own_build && !swapped ? &field<uint64_t>(manager, kManagerCacheRoot) : nullptr;
    uint64_t root = cache_root ? *cache_root : 0;
    if (cache_root) *cache_root &= 1;
    uintptr_t result = g_spawner_event(entity, event);
    if (cache_root) *cache_root = root;
    if (swapped && companion.buffer) {
        int key = member;
        CachedBuild* entry = (CachedBuild*)((void* (*)(void*, int*))kCacheSlot)(manager + kManagerCache + 0x10, &key);
        if (entry) *entry = companion;
    }
    if (as_guest) {
        field<int>(slot, kSlotId) = member;
        field<int>(holder, 0x08) = saved[0], field<int>(holder, 0x14) = saved[1], field<int>(holder, 0x18) = saved[2];
    }
    if (body && id == kSpawnerSpawned) {
        if (body->wanted) {
            body->worn = true;
            if (body->hub) list_member(manager, slot, true);
            log_line("party member %d (slot %d) now wears %s's body, %s", member, index, body->character.name,
                     !swapped ? "with a new build" : from_save ? "with the build the host's campaign keeps for it" : "with the build from the guest's file");
        } else {
            log_line("party member %d (slot %d) is itself again", member, index);
            free(body->build);
            memset(body, 0, sizeof *body);
        }
    }
    if ((g_trace || as_guest) && g_spawner_logged++ < 200)
        log_line("party spawner %p event %08x: fixed index %d, slot member %d%s; published member %d class %d race %d gender %d", entity, id,
                 index, member, as_guest ? " (queried for a guest's character)" : "", spawner_output(entity, 0x30),
                 spawner_output(entity, 0x38), spawner_output(entity, 0x40), spawner_output(entity, 0x48));
    return result;
}

// Setup, on the host.
// --- Hubs ---
// In a hub (Haven, Skyhold) the game dissolves the party: slots 1 to 3 keep no member and no fixed index
// (state 0, -1), and the level never tells its party spawners to make anyone. The party still asks
// (PartyManagerSpawnPlayerMessage), but the level entity that hears it fires an event that the hub's
// graph does not lead to the spawners. So a guest's character is made there by the DLL doing what the
// level does elsewhere: the slot is set up as asked to spawn, and the spawner with the slot's fixed
// index (the hub has one for each slot, see the init hook) is sent "query" and then "spawn". The
// spawner hook above makes it the guest's body, and "spawned" gives it to the slot as anywhere else.
GAME uintptr_t kEntityEventMethods = 0x141DE07C0;  // an entity event: {methods, id, 0}
GAME uintptr_t kSpawnerInit = 0x14397997F, kSpawnerDeinit = 0x143979AAA;
const int kSpawnerInitSlot = 14, kSpawnerDeinitSlot = 18;
typedef uintptr_t (*EntityLifeFn)(void* entity, void* a, void* b, void* c);
static void* g_party_spawners[32];
static int g_party_spawner_count = 0;

static uintptr_t party_spawner_init_hook(void* entity, void* a, void* b, void* c) {
    EnterCriticalSection(&g_lock);
    if (g_party_spawner_count < 32) g_party_spawners[g_party_spawner_count++] = entity;
    LeaveCriticalSection(&g_lock);
    return ((EntityLifeFn)kSpawnerInit)(entity, a, b, c);
}

static uintptr_t party_spawner_deinit_hook(void* entity, void* a, void* b, void* c) {
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_party_spawner_count; i++)
        if (g_party_spawners[i] == entity) {
            g_party_spawners[i] = g_party_spawners[--g_party_spawner_count];
            break;
        }
    LeaveCriticalSection(&g_lock);
    return ((EntityLifeFn)kSpawnerDeinit)(entity, a, b, c);
}

// The level changes: a hub's slots go with it, so their bodies have nothing to make again in the next
// level (whose slot of the same index belongs to a companion).
void forget_hub_bodies() {
    for (int i = 0; i < kBodies; i++) {
        if (!g_bodies[i].hub) continue;
        log_line("hub: %s's character is forgotten with the hub's slot %d", g_bodies[i].character.name, i);
        free(g_bodies[i].build);
        memset(&g_bodies[i], 0, sizeof g_bodies[i]);
    }
}

bool party_in_hub(char* party) {
    Vector& slots = field<Vector>(party, kSlots);
    int count = (int)((slots.end - slots.begin) / kSlotSize);
    if (count < 2 || field<uint32_t>(slots.begin, kSlotState) != 3) return false;
    for (int i = 1; i < count; i++) {
        char* slot = slots.begin + i * kSlotSize;
        if (field<uint32_t>(slot, kSlotState) != 0 || field<int>(slot, kSlotIndex) != -1) return false;
    }
    return true;
}

char* hub_slot(char* party, int* index) {
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin + kSlotSize; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        int i = (int)((slot - slots.begin) / kSlotSize);
        if (i >= kBodies || field<uint32_t>(slot, kSlotState) != 0 || g_bodies[i].wanted || g_bodies[i].leaving) continue;
        *index = i;
        return slot;
    }
    return nullptr;
}

bool spawn_in_hub(char* slot, int index, uint32_t member) {
    // Each slot has two spawners with its fixed index; the one whose query outputs (+0x30: member, class,
    // race, gender) lead to the graph's blueprint query is the one that can make a character to order.
    void* spawners[4];
    int found = 0, wired = -1;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_party_spawner_count && found < 4; i++) {
        if (spawner_fixed_index(g_party_spawners[i]) != index) continue;
        if (wired < 0 && field<void*>(g_party_spawners[i], 0x30)) wired = found;
        spawners[found++] = g_party_spawners[i];
    }
    int total = g_party_spawner_count;
    LeaveCriticalSection(&g_lock);
    if (wired < 0) {
        log_line("hub: no party spawner with fixed index %d and query outputs, among the level's %d (%d with that index)", index,
                 total, found);
        return false;
    }
    spawners[0] = spawners[wired];
    field<int>(slot, kSlotIndex) = index;
    field<uint32_t>(slot, kSlotId) = member;
    field<uint32_t>(slot, kSlotWantedId) = member;
    field<uint32_t>(slot, kSlotWantedState) = 3;
    field<uint32_t>(slot, kSlotState) = 4;  // asked to spawn, as the party leaves a slot until "spawned"
    struct {
        uintptr_t methods;
        uint32_t id;
        uint32_t spare;
        uint64_t source;
    } event = {kEntityEventMethods, kSpawnerQuery, 0, 0};
    spawner_event_hook(spawners[0], &event);
    event.id = kSpawnerSpawn;
    spawner_event_hook(spawners[0], &event);
    log_line("hub: slot %d set up for party member %u, and its spawner %p (of %d with that index, %d in the level) told to make it",
             index, member, spawners[0], found, total);
    return true;
}

void install_spawners() {
    g_spawner_event = (EntityEventFn2)kSpawnerEvent;
    void** methods = (void**)kSpawnerMethods;
    if ((uintptr_t)methods[kSpawnerEventSlot] != kSpawnerEvent ||
        !replace_method(kSpawnerMethods, kSpawnerEventSlot, (void*)spawner_event_hook))
        log_line("cannot watch the party spawners");
    if ((uintptr_t)methods[kSpawnerInitSlot] != kSpawnerInit || (uintptr_t)methods[kSpawnerDeinitSlot] != kSpawnerDeinit ||
        !replace_method(kSpawnerMethods, kSpawnerInitSlot, (void*)party_spawner_init_hook) ||
        !replace_method(kSpawnerMethods, kSpawnerDeinitSlot, (void*)party_spawner_deinit_hook))
        log_line("cannot keep the party spawners: no guest's character in hubs");
}

// The slot (fixed index) whose member is this one and that wears a guest's body, or -1.
int body_of_member(int member) {
    char* manager = (char*)((void* (*)())kPartyManager)();
    for (int i = 0; manager && member >= 0 && i < kBodies; i++) {
        if (!g_bodies[i].wanted || !g_bodies[i].worn) continue;
        char* slot = (char*)((void* (*)(void*, int))kSlotByIndex)(manager, i);
        if (slot && field<int>(slot, kSlotId) == member) return i;
    }
    return -1;
}

}  // namespace anchor
