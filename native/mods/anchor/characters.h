// Custom characters: the creator's data and face, the files kept in
// Documents\BioWare\Dragon Age Inquisition\Co-op, a guest's own character and the characters
// guests bring to the host.

#pragma once

#include "core.h"

namespace anchor {

// A custom character as the character creator made it: what CharacterCreationResponsePlayerCharacter-
// DataMessage carries (race, gender, class and the like, the name). The client's character-creation
// holder keeps the same values from +0x08 (values), +0x20 (name) and +0x28 (more).
struct CustomCharacter {
    uint32_t values[6];  // message +0x28..+0x3C: class, subclass, background, gender, race, voice
    uint32_t more[7];    // message +0x48..+0x60: difficulty, the four words of the character's ID, ?, height
    char name[64];       // message +0x40
};

const int kHolderValues = 0x08, kHolderName = 0x20, kHolderMore = 0x28;
extern CustomCharacter g_character;
extern bool g_have_character;
extern sockaddr_in g_sent_character[16];
extern int g_sent_character_count;
extern ULONGLONG g_character_asked;
void character_id(const CustomCharacter& character, char* text);
bool same_character(const CustomCharacter& a, const CustomCharacter& b);
bool plausible_character(const CustomCharacter& character);

// The character's face. The character creator's result is one record per custom head in the client's
// character-creation holder (+0x48: vector of 0xE8-byte records), read from the save on the host's
// client. Record: +0x00 vector shader parameters (0x20 each), +0x20 texture shader parameters (8 each),
// +0x40 body shader handles (4 each), +0x60 six index bytes (head override, gender, race, hair, beard,
// horns) and two spare, +0x68 head variations (vectors of face vertex bytes, 0x20 each), +0x88 bone
// offsets (0x10 each), +0xA8 bone name hashes (4 each), +0xC8 the creator's DNA (bytes). Every vector
// is {begin, end, capacity, allocator}. The sending DLL flattens the record into a blob and sends it in
// pieces; the receiving DLL rebuilds the record (see install_face).
struct GameVector {
    char* begin;
    char* end;
    char* capacity;
    void* arena;
};

const int kFaceRecord = 0xE8;
const int kFaceArrays[] = {0x00, 0x20, 0x40, 0x88, 0xA8, 0xC8};  // the plain arrays, in blob order
const int kFaceHeads = 0x68;
const int kFaceIndexBytes = 0x60;
const uint32_t kFaceChunk = 1200;
const uint32_t kFaceMax = 1 << 20;
const uint32_t kFacePieces = (kFaceMax + kFaceChunk - 1) / kFaceChunk;
const uint32_t kNothingMissing = 0xFFFFFFFF;

// A flattened face on either end of a transfer.
struct Blob {
    char* data;
    uint32_t size;  // 0 with ready set: there is no face
    bool ready;     // sender: flattened; receiver: complete
    ULONGLONG asked;
    uint8_t pieces[kFacePieces];  // receiver: which pieces came
};

extern char* g_holder;
extern Blob g_face;
bool flatten_record(const char* record, Blob& blob);
void flatten_face();
void write_whole(const wchar_t* path, const void* data, uint32_t size);
bool write_character(const wchar_t* path, const CustomCharacter& character, const Blob& face, const Blob& build);
bool read_character(const wchar_t* path, CustomCharacter& character, Blob& face, Blob* build = nullptr);

// The party slots (by fixed index) whose characters are guests' own, the head id their face gets on
// every client, and whose character it is.
struct WornFace {
    int32_t index;
    int32_t head_id;
    uint32_t character[4];  // the character's ID
};

struct Wears {
    uint32_t count;
    WornFace faces[4];
    int32_t members[4];  // appended for wire compatibility, indexed by fixed slot
};

extern Wears g_worn;

// The host's answer to a guest's hello.
struct Welcome {
    uint8_t playing;        // the host has a campaign loaded (else the rest is empty)
    uint8_t known;          // the host has a character of this guest's in it
    uint32_t campaign[4];   // ID of the host's save character
    char name[64];          // the name of the guest's character there
};

extern uint8_t g_guest_id[16];
extern bool g_have_guest_id;
extern uint32_t g_campaign[4];
extern bool g_have_campaign;
extern CustomCharacter g_mine;
extern bool g_have_mine;
extern Blob g_my_face;
extern Blob g_my_build;
extern bool g_mine_taken;
void load_guest_id();
bool my_character_path(wchar_t* path);
void load_my_character();
void offer_my_character(SOCKET udp, const sockaddr_in& host);
extern ULONGLONG g_party_alive_at;
extern ULONGLONG g_server_stopped_at;

// Host: the characters its guests brought.
struct GuestCharacter {
    sockaddr_in from;
    uint8_t guest_id[16];
    CustomCharacter character;
    Blob face;
    Blob build;  // the one this host kept, else the guest's; ready with size 0: none
};

extern GuestCharacter* g_guest_characters[16];
extern int g_guest_character_count;
GuestCharacter* guest_character(const sockaddr_in& from);
bool guest_character_path(const uint8_t* guest_id, wchar_t* path);
void store_guest_character(const GuestCharacter& guest);
void pull_guest_faces(SOCKET udp);
void ask_guest_next(SOCKET udp, const sockaddr_in& from, GuestCharacter& guest);

}  // namespace anchor
