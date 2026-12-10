// Custom characters: the creator's data and face, the files kept in
// Documents\BioWare\Dragon Age Inquisition\Co-op, a guest's own character and the characters
// guests bring to the host.

#include "characters.h"
#include "secure.h"
#include "log.h"
#include "side_channel.h"

namespace anchor {

CustomCharacter g_character;     // host: its save's character; guest: the host's, once it came
bool g_have_character = false;
sockaddr_in g_sent_character[16];  // host: the guests' addresses it sent its character to
int g_sent_character_count = 0;
ULONGLONG g_character_asked = 0;  // guest: when it last asked

// The character creator gives each new character an ID of four random words: it names the files.
void character_id(const CustomCharacter& character, char* text) {
    snprintf(text, 33, "%08X%08X%08X%08X", character.more[1], character.more[2], character.more[3], character.more[4]);
}

// A character that came from the other DLL: class, gender and race go into the game's own fields, which
// pick blueprints by them, so only the values the character creator makes pass (class 0 to 2, gender
// 0 or 1, race 0 to 3; a saved Inquisitor came as class 0, a new warrior as class 1).
bool plausible_character(const CustomCharacter& character) {
    return character.values[0] <= 2 && character.values[3] <= 1 && character.values[4] <= 3;
}

bool same_character(const CustomCharacter& a, const CustomCharacter& b) {
    return memcmp(a.more + 1, b.more + 1, 4 * sizeof a.more[0]) == 0;
}

char* g_holder = nullptr;  // this client's character-creation holder
Blob g_face;               // host: its flattened face; guest: the host's, being received

// The blob is {u32 version, 8 index bytes, u32 size of each plain array, u32 head count, u32 size of
// each head}, then the bytes in that order. False when it would be too large.
bool flatten_record(const char* record, Blob& blob) {
    const GameVector* heads = (const GameVector*)(record + kFaceHeads);
    uint32_t head_count = (uint32_t)((heads->end - heads->begin) / sizeof(GameVector));
    uint32_t size = 4 + 8 + 4 * 6 + 4 + 4 * head_count;
    for (int offset : kFaceArrays) size += (uint32_t)(((const GameVector*)(record + offset))->end - ((const GameVector*)(record + offset))->begin);
    for (uint32_t i = 0; i < head_count; i++) size += (uint32_t)(((GameVector*)heads->begin)[i].end - ((GameVector*)heads->begin)[i].begin);
    char* data = size <= kFaceMax ? (char*)malloc(size) : nullptr;
    if (!data) return false;
    char* out = data;
    auto put = [&](const void* bytes, uint32_t length) { memcpy(out, bytes, length); out += length; };
    uint32_t version = 1;
    put(&version, 4);
    put(record + kFaceIndexBytes, 8);
    for (int offset : kFaceArrays) {
        uint32_t length = (uint32_t)(((const GameVector*)(record + offset))->end - ((const GameVector*)(record + offset))->begin);
        put(&length, 4);
    }
    put(&head_count, 4);
    for (uint32_t i = 0; i < head_count; i++) {
        uint32_t length = (uint32_t)(((GameVector*)heads->begin)[i].end - ((GameVector*)heads->begin)[i].begin);
        put(&length, 4);
    }
    for (int offset : kFaceArrays) {
        const GameVector* array = (const GameVector*)(record + offset);
        put(array->begin, (uint32_t)(array->end - array->begin));
    }
    for (uint32_t i = 0; i < head_count; i++) {
        GameVector& head = ((GameVector*)heads->begin)[i];
        put(head.begin, (uint32_t)(head.end - head.begin));
    }
    free(blob.data);
    blob.data = data;
    blob.size = size;
    blob.ready = true;
    return true;
}

// Host: flattens its save character's face once. Call with g_lock held.
void flatten_face() {
    if (g_face.ready) return;
    g_face.ready = true;
    GameVector* records = g_holder ? (GameVector*)(g_holder + 0x48) : nullptr;
    if (!records || records->end - records->begin < kFaceRecord) {
        log_line("the save's character has no face record to send");
        return;
    }
    if (!flatten_record(records->begin, g_face)) {
        log_line("the save's character's face is too large to send");
        return;
    }
    log_line("the save's character's face: %u bytes", g_face.size);
}
// A guest plays a character of its own in each host's campaign; a campaign is named by the ID of the
// host's save character. The guest keeps its character for a campaign in characters\<campaign>.dat, and
// the host keeps each guest's in guests\<campaign>\<guest ID>.dat, the guest ID being a random number
// each guest's game makes once (guest-id). File: "DAICHAR" and a version byte, the CustomCharacter,
// u32 face size, the face blob, and from version 2 on u32 build size and the build (as the party's
// member cache keeps one: see CachedBuild).

const char kCharacterFileMagic[8] = {'D', 'A', 'I', 'C', 'H', 'A', 'R', 2};

// The folder, created when missing, with `name` appended. False when there is no Documents folder.
static bool coop_path(const wchar_t* folder, const wchar_t* name, wchar_t* path) {
    if (SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, path) != S_OK) return false;
    const wchar_t* parts[] = {L"\\BioWare\\Dragon Age Inquisition\\Co-op", folder};
    for (const wchar_t* part : parts) {
        if (!part) continue;
        if (wcslen(path) + wcslen(part) + 2 >= MAX_PATH) return false;
        // Each folder on the way, made when missing.
        for (const wchar_t* at = part; *at; at++) {
            if (*at == L'\\' && at != part) CreateDirectoryW(path, nullptr);
            size_t length = wcslen(path);
            path[length] = *at;
            path[length + 1] = 0;
        }
        CreateDirectoryW(path, nullptr);
    }
    if (wcslen(path) + wcslen(name) + 2 >= MAX_PATH) return false;
    wcscat(path, L"\\");
    wcscat(path, name);
    return true;
}

void write_whole(const wchar_t* path, const void* data, uint32_t size) {
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(file, data, size, &written, nullptr);
    CloseHandle(file);
}

bool write_character(const wchar_t* path, const CustomCharacter& character, const Blob& face, const Blob& build) {
    wchar_t temporary[MAX_PATH + 8];
    swprintf(temporary, MAX_PATH + 8, L"%ls.new", path);
    HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written;
    bool ok = WriteFile(file, kCharacterFileMagic, 8, &written, nullptr) &&
              WriteFile(file, &character, sizeof character, &written, nullptr) &&
              WriteFile(file, &face.size, 4, &written, nullptr) &&
              (!face.size || WriteFile(file, face.data, face.size, &written, nullptr)) &&
              WriteFile(file, &build.size, 4, &written, nullptr) &&
              (!build.size || WriteFile(file, build.data, build.size, &written, nullptr));
    CloseHandle(file);
    // Replaced in one step, so that a crash never leaves half a character.
    if (!ok || !MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temporary);
        return false;
    }
    return true;
}

// A u32 size and that many bytes (at most kFaceMax).
static bool read_sized(HANDLE file, Blob& blob) {
    DWORD got;
    uint32_t size = 0;
    if (!ReadFile(file, &size, 4, &got, nullptr) || got != 4 || size > kFaceMax) return false;
    char* data = size ? (char*)malloc(size) : nullptr;
    if (size && (!data || !ReadFile(file, data, size, &got, nullptr) || got != size)) {
        free(data);
        return false;
    }
    free(blob.data);
    blob.data = data;
    blob.size = size;
    blob.ready = true;
    return true;
}

// `build` may be null; a version-1 file has none (size 0).
bool read_character(const wchar_t* path, CustomCharacter& character, Blob& face, Blob* build) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char magic[8];
    DWORD got;
    bool ok = ReadFile(file, magic, 8, &got, nullptr) && got == 8 && memcmp(magic, kCharacterFileMagic, 7) == 0 &&
              (magic[7] == 1 || magic[7] == 2) && ReadFile(file, &character, sizeof character, &got, nullptr) &&
              got == sizeof character;
    Blob read_face = {}, read_build = {};
    ok = ok && read_sized(file, read_face);
    if (ok && magic[7] >= 2) ok = read_sized(file, read_build);
    read_build.ready = true;
    CloseHandle(file);
    if (!ok) {
        free(read_face.data);
        free(read_build.data);
        return false;
    }
    character.name[sizeof character.name - 1] = 0;
    free(face.data);
    face = read_face;
    if (build) {
        free(build->data);
        *build = read_build;
    } else {
        free(read_build.data);
    }
    return true;
}
Wears g_worn = {};  // guest: as the host last told

uint8_t g_guest_id[16];      // guest: made once, kept in guest-id
bool g_have_guest_id = false;
uint32_t g_campaign[4];      // guest: the host's campaign, from its welcome
bool g_have_campaign = false;
CustomCharacter g_mine;      // guest: its character in that campaign
bool g_have_mine = false;
Blob g_my_face;
Blob g_my_build;             // ready, size 0: none
bool g_mine_taken = false;   // the host has all of it
static ULONGLONG g_mine_offered = 0;

// Guest: reads its ID, or makes one. Call on the game's main thread, never while the DLL loads.
void load_guest_id() {
    if (g_have_guest_id) return;
    wchar_t path[MAX_PATH];
    if (!coop_path(nullptr, L"guest-id", path)) return;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    char text[33] = "";
    DWORD got = 0;
    if (file != INVALID_HANDLE_VALUE) {
        ReadFile(file, text, 32, &got, nullptr);
        CloseHandle(file);
    }
    bool ok = got == 32;
    for (int i = 0; ok && i < 16; i++) {
        unsigned value;
        ok = sscanf(text + 2 * i, "%2x", &value) == 1;
        g_guest_id[i] = (uint8_t)value;
    }
    if (!ok) {
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        uint64_t seed = (uint64_t)counter.QuadPart ^ ((uint64_t)GetCurrentProcessId() << 32) ^ GetTickCount64();
        for (int i = 0; i < 16; i++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            g_guest_id[i] = (uint8_t)(seed >> 56);
        }
        for (int i = 0; i < 16; i++) snprintf(text + 2 * i, 3, "%02X", g_guest_id[i]);
        file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD written;
            WriteFile(file, text, 32, &written, nullptr);
            CloseHandle(file);
        }
        log_line("made this guest's ID: %s", text);
    }
    g_have_guest_id = true;
}

// Guest: its character in the host's campaign, if it made one. Call with the campaign known.
bool my_character_path(wchar_t* path) {
    char campaign[33];
    hex_words(g_campaign, campaign);
    wchar_t name[48];
    swprintf(name, 48, L"%hs.dat", campaign);
    return coop_path(L"\\characters", name, path);
}

void load_my_character() {
    wchar_t path[MAX_PATH];
    CustomCharacter character;
    Blob face = {}, build = {};
    if (!my_character_path(path) || !read_character(path, character, face, &build)) return;
    EnterCriticalSection(&g_lock);
    g_mine = character;
    free(g_my_face.data);
    g_my_face = face;
    free(g_my_build.data);
    g_my_build = build;
    g_have_mine = true;
    g_mine_taken = false;
    LeaveCriticalSection(&g_lock);
    log_line("your character in this campaign: %s (class %d, gender %d, race %d), face of %u bytes, build of %u bytes", character.name,
             character.values[0], character.values[3], character.values[4], face.size, build.size);
}

// Guest: offers its character to the host once a second, until the host has it. Call with g_lock held.
void offer_my_character(SOCKET udp, const sockaddr_in& host) {
    if (g_host || !g_have_mine || g_mine_taken) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_mine_offered + 1000) return;
    g_mine_offered = now;
    char offer[9 + 16 + sizeof(CustomCharacter) + 8];
    memcpy(offer, kSideMagic, 8);
    offer[8] = kOfferCharacter;
    memcpy(offer + 9, g_guest_id, 16);
    memcpy(offer + 9 + 16, &g_mine, sizeof g_mine);
    memcpy(offer + 9 + 16 + sizeof g_mine, &g_my_face.size, 4);
    memcpy(offer + 9 + 16 + sizeof g_mine + 4, &g_my_build.size, 4);
    send_sealed(udp, offer, sizeof offer, host);
}

ULONGLONG g_party_alive_at = 0;  // host: when its server's party manager last updated
ULONGLONG g_server_stopped_at = 0;  // host: when its server was last stopped
GuestCharacter* g_guest_characters[16];
int g_guest_character_count = 0;

GuestCharacter* guest_character(const sockaddr_in& from) {
    for (int i = 0; i < g_guest_character_count; i++)
        if (g_guest_characters[i]->from.sin_addr.s_addr == from.sin_addr.s_addr && g_guest_characters[i]->from.sin_port == from.sin_port)
            return g_guest_characters[i];
    return nullptr;
}

// Host: where it keeps a guest's character in the campaign it plays. False without a campaign.
bool guest_character_path(const uint8_t* guest_id, wchar_t* path) {
    if (!g_have_character) return false;
    char campaign[33], guest[33];
    hex_words(g_character.more + 1, campaign);
    for (int i = 0; i < 16; i++) snprintf(guest + 2 * i, 3, "%02X", guest_id[i]);
    wchar_t folder[48], name[48];
    swprintf(folder, 48, L"\\guests\\%hs", campaign);
    swprintf(name, 48, L"%hs.dat", guest);
    return coop_path(folder, name, path);
}

// Host: a guest's character came whole: kept on disk for when the guest comes back. Call with g_lock held.
void store_guest_character(const GuestCharacter& guest) {
    char id[33];
    character_id(guest.character, id);
    wchar_t path[MAX_PATH];
    bool stored = guest_character_path(guest.guest_id, path) && write_character(path, guest.character, guest.face, guest.build);
    log_line("%s the guest's character %s (%s), face of %u bytes, build of %u bytes", stored ? "stored" : "could not store",
             guest.character.name, id, guest.face.size, guest.build.size);
}

// Host: asks each guest for the pieces of its face, then of its build, it still misses. Call with g_lock held.
void pull_guest_faces(SOCKET udp) {
    for (int i = 0; i < g_guest_character_count; i++) {
        GuestCharacter* guest = g_guest_characters[i];
        if (!guest->face.ready)
            ask_pieces(udp, guest->from, kAskGuestFace, guest->face);
        else
            ask_pieces(udp, guest->from, kAskGuestBuild, guest->build);
    }
}

// Host: what to ask a guest next for its character, or that it has it all.
void ask_guest_next(SOCKET udp, const sockaddr_in& from, GuestCharacter& guest) {
    if (!guest.face.ready)
        send_ask(udp, from, kAskGuestFace, first_missing(guest.face));
    else if (!guest.build.ready)
        send_ask(udp, from, kAskGuestBuild, first_missing(guest.build));
    else
        send_ask(udp, from, kAskGuestFace, kNothingMissing);
}

}  // namespace anchor
