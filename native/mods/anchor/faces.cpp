// Faces: face records in the character-creation holder, and the guests' faces on their characters.

#include "faces.h"
#include "bodies.h"
#include "characters.h"
#include "log.h"
#include "record_header.h"

namespace anchor {

// Guest: rebuilds the host's face record (see flatten_face) in the holder's empty vector, with the
// game's own allocator, so that the game frees it as one of its own. Call with g_lock held.
// Rebuilds a flattened face (see flatten_record) as a record, with the game's own allocator so that the
// game frees it as one of its own, into `record` (0xE8 bytes). head_id >= 0 replaces the record's head
// override id (index byte 0), the id a character's appearance component looks the record up by.
static bool build_record(const Blob& face, int head_id, char* record) {
    if (!face.ready || !face.size) return false;
    const char* in = face.data;
    const char* limit = face.data + face.size;
    auto take = [&](uint32_t length) -> const char* {
        if (length > (uint32_t)(limit - in)) return nullptr;
        const char* at = in;
        in += length;
        return at;
    };
    const char* version = take(4);
    const char* index = take(8);
    uint32_t sizes[6], head_count = 0;
    for (uint32_t& size : sizes) {
        const char* at = take(4);
        if (!at) return false;
        memcpy(&size, at, 4);
    }
    const char* count = take(4);
    if (!version || !index || !count) return false;
    memcpy(&head_count, count, 4);
    if (head_count > 16) return false;
    uint32_t head_sizes[16];
    for (uint32_t i = 0; i < head_count; i++) {
        const char* at = take(4);
        if (!at) return false;
        memcpy(&head_sizes[i], at, 4);
    }
    void* arena = (void*)kMessageArena;
    auto allocate = [&](uint32_t length) -> char* {
        char* memory = length ? (char*)((void* (*)(size_t, void*))kAllocate)(length, arena) : nullptr;
        return memory;
    };
    auto fill = [&](GameVector& vector, const char* data, uint32_t length) -> bool {
        vector = {nullptr, nullptr, nullptr, arena};
        if (!length) return true;
        char* memory = allocate(length);
        if (!memory) return false;
        memcpy(memory, data, length);
        vector = {memory, memory + length, memory + length, arena};
        return true;
    };
    memset(record, 0, kFaceRecord);
    memcpy(record + kFaceIndexBytes, index, 8);
    if (head_id >= 0) record[kFaceIndexBytes] = (char)head_id;
    for (int i = 0; i < 6; i++) {
        const char* data = take(sizes[i]);
        if (!data || !fill(*(GameVector*)(record + kFaceArrays[i]), data, sizes[i])) return false;
    }
    GameVector& heads = *(GameVector*)(record + kFaceHeads);
    char* list = allocate(head_count * sizeof(GameVector));
    if (head_count && !list) return false;
    heads = {list, list + head_count * sizeof(GameVector), list + head_count * sizeof(GameVector), arena};
    for (uint32_t i = 0; i < head_count; i++) {
        const char* data = take(head_sizes[i]);
        if (!data || !fill(((GameVector*)list)[i], data, head_sizes[i])) return false;
    }
    return true;
}

// Puts a face record in a client's character-creation holder: in place of the one with the same head
// id, or added to the vector (a new array; the old one is left to the game's heap, as it may still be
// read this frame). Call with g_lock held.
static bool put_face_record(char* holder, const Blob& face, int head_id) {
    GameVector* records = (GameVector*)(holder + 0x48);
    void* arena = (void*)kMessageArena;
    alignas(16) char record[kFaceRecord];
    if (!build_record(face, head_id, record)) return false;
    size_t count = (size_t)(records->end - records->begin) / kFaceRecord;
    for (size_t i = 0; i < count; i++) {
        char* existing = records->begin + i * kFaceRecord;
        if (existing[kFaceIndexBytes] == record[kFaceIndexBytes]) {
            memcpy(existing, record, kFaceRecord);  // the old one's arrays are left behind
            return true;
        }
    }
    char* array = (char*)((void* (*)(size_t, void*))kAllocate)((count + 1) * kFaceRecord, arena);
    if (!array) return false;
    if (count) memcpy(array, records->begin, count * kFaceRecord);
    memcpy(array + count * kFaceRecord, record, kFaceRecord);
    *records = {array, array + (count + 1) * kFaceRecord, array + (count + 1) * kFaceRecord, arena};
    return true;
}

// Guest: the host's face record, in the holder's empty vector.
void install_face(char* holder) {
    GameVector* records = (GameVector*)(holder + 0x48);
    if (!g_face.ready || !g_face.size || records->begin != records->end) return;
    if (!put_face_record(holder, g_face, -1)) return;
    const char* index = records->begin + kFaceIndexBytes;
    log_line("the host's character's face is in place: head %d, gender %d, race %d, hair %d", (int8_t)index[0],
             (int8_t)index[1], (int8_t)index[2], (int8_t)index[3]);
}

// A character's own face. Each character's appearance override component (ClientBWAppearanceOverride-
// Component) keeps a head override id (+0x88, from its spawn data or its blueprint: 0 for any
// Inquisitor, -1 for most others) and looks up the face record with that id (index byte 0) in the
// client's character-creation holder. A guest's character gets an id of its own and its record; the
// component's message listener (+0x38) then applies it again when told the appearance changed.
GAME uintptr_t kFindComponent = 0x143978F8B;      // (entity, type info): the entity's component of that type
GAME uintptr_t kAppearanceType = 0x142D3EA60;     // ClientBWAppearanceOverrideComponent
GAME uintptr_t kAppearanceMethods = 0x141E55B50;
GAME uintptr_t kAppearanceListener = 0x1433D6E54; // (component + 0x38, message): only the type (+0xC) is read
const int kAppearanceHeadId = 0x88;
const uint32_t kAppearanceCategory = 0x244E60FB, kAppearanceChanged = 0xDDF062CD;  // AppearanceOnAppearanceChangedMessage

bool wear_face(char* character, const Blob& face, int head_id) {
    char* component = (char*)((void* (*)(void*, const void*))kFindComponent)(character, (const void*)kAppearanceType);
    if (!component || *(uintptr_t*)component != kAppearanceMethods || !g_holder) return false;
    EnterCriticalSection(&g_lock);
    bool put = put_face_record(g_holder, face, head_id);
    LeaveCriticalSection(&g_lock);
    if (!put) return false;
    int before = field<int>(component, kAppearanceHeadId);
    field<int>(component, kAppearanceHeadId) = head_id;
    alignas(16) uint8_t message[0x40] = {};
    field<uint32_t>(message, 8) = kAppearanceCategory;
    field<uint32_t>(message, 0xC) = kAppearanceChanged;
    ((void (*)(void*, void*))kAppearanceListener)(component + 0x38, message);
    log_line("a character (%p) wears a face of its own: head id %d (was %d)", character, head_id, before);
    return true;
}

// Portraits omit empty slots. Resolve by party member id and cache each dressed creature
// by its fixed slot, even when its portrait is at a different index.
void* g_dressed[kBodies];
static bool g_no_face_logged = false;

// Diagnostics: a file anchor-redress next to the DLL puts the faces on again.
static ULONGLONG g_redress_checked = 0;

void check_redress() {
    ULONGLONG now = GetTickCount64();
    if (now < g_redress_checked + 1000) return;
    g_redress_checked = now;
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-redress", path);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    CloseHandle(file);
    DeleteFileW(path);
    memset(g_dressed, 0, sizeof g_dressed);
    log_line("diagnostics: the faces are put on again");
}

void dress_portraits(void* party, Vector* members) {
    Wears wears = {};
    if (g_host) {
        wears = worn_faces();
    } else {
        EnterCriticalSection(&g_lock);
        wears = g_worn;
        LeaveCriticalSection(&g_lock);
    }
    bool active[kBodies] = {};
    for (uint32_t i = 0; i < wears.count; i++) {
        int index = wears.faces[i].index;
        if (index < 0 || index >= kBodies) continue;
        char* creature = nullptr;
        if (wears.members[index] >= 0) {
            creature = client_party_member(party, wears.members[index]);
        } else if (members->end - members->begin >= (index + 1) * 8) {
            // Older hosts only announced the fixed slot.
            void** reference = *(void***)(members->begin + index * 8);
            creature = reference && *reference ? (char*)*reference - 8 : nullptr;
        }
        if (!creature) continue;
        active[index] = true;
        if (creature == g_dressed[index]) continue;
        g_dressed[index] = nullptr;
        const Blob* face = nullptr;
        if (g_host) {
            face = g_bodies[index].own ? &g_bodies[index].own->face : nullptr;
        } else if (g_have_mine && memcmp(wears.faces[i].character, g_mine.more + 1, sizeof wears.faces[i].character) == 0) {
            face = &g_my_face;
        }
        if (!face) {
            if (!g_no_face_logged) log_line("party slot %d wears another guest's character, whose face this game does not have", index);
            g_no_face_logged = true;
            continue;
        }
        if (face->ready && wear_face(creature, *face, wears.faces[i].head_id)) g_dressed[index] = creature;
    }
    for (int i = 0; i < kBodies; i++)
        if (!active[i]) g_dressed[i] = nullptr;
}

}  // namespace anchor
