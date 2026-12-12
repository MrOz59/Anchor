// The character creator: a new character's data, face and build, and opening the creator from
// the main menu.

#include "creator.h"
#include "bodies.h"
#include "characters.h"
#include "faces.h"
#include "join.h"
#include "log.h"
#include "net.h"
#include "party.h"
#include "ui.h"

namespace anchor {

// Guest: the build of the character it makes, taken in its own game once the character has its name
// (see keep_new_character), from the party's Inquisitor: the class's starting equipment, abilities and
// stats, which a body made from the Inquisitor's blueprint on the host's server does not get by itself.
enum BuildStage { kBuildIdle, kBuildWanted, kBuildTaken };
static BuildStage g_build_stage = kBuildIdle;  // with g_lock
static Blob g_new_build;                       // with g_lock
// Diagnostics (ANCHOR_BUILD_PROBE=1, guest): while a character is made, the Inquisitor's build every
// 5 seconds, written next to the DLL as anchor-probe-<seconds>.bin whenever its size changes.
static bool g_build_probe = false;
static ULONGLONG g_probe_start = 0, g_probe_next = 0;
static uint32_t g_probe_size = 0;
static bool g_creating = false;  // a new game's character is being made in this game

void capture_my_build(char* party) {
    if (g_host) return;
    ULONGLONG now = GetTickCount64();
    if (g_build_probe && g_creating && now >= g_probe_next) {
        if (!g_probe_start) g_probe_start = now;
        g_probe_next = now + 5000;
        void* creature = member_creature(party, kInquisitorMember);
        Blob build = {};
        if (creature && copy_build(party, creature, build) && build.size != g_probe_size) {
            g_probe_size = build.size;
            wchar_t name[48], path[MAX_PATH];
            swprintf(name, 48, L"anchor-probe-%03u.bin", (unsigned)((now - g_probe_start) / 1000));
            beside_dll(name, path);
            write_whole(path, build.data, build.size);
            log_line("probe: the Inquisitor's build is %u bytes now (%ls)", build.size, name);
        } else if (!creature) {
            log_line("probe: no Inquisitor in the party");
        }
        free(build.data);
    }
    EnterCriticalSection(&g_lock);
    bool wanted = g_build_stage == kBuildWanted;
    LeaveCriticalSection(&g_lock);
    if (!wanted) return;
    void* creature = member_creature(party, kInquisitorMember);
    Blob build = {};
    if (!creature || !copy_build(party, creature, build)) return;
    EnterCriticalSection(&g_lock);
    free(g_new_build.data);
    g_new_build = build;
    g_build_stage = kBuildTaken;
    LeaveCriticalSection(&g_lock);
}

// The client's character-creation holder (client party manager + 0x350) asks for the player's character
// when a level is loaded; in single player the server's character-creation manager answers at once,
// from the save. The host keeps that answer to send to guests. A guest's game has no server of its
// own, so nobody answers there, and the DLL does it with the host's character.
GAME uintptr_t kCreatorHolderMethods = 0x141E84080;  // method table of the holder's listener (holder + 0x68)
GAME uintptr_t kCreatorHolderHandler = 0x1434D0B22;  // entry 0: (listener, message)
const uint32_t kCreatorCategory = 0xA3E89A35;
const uint32_t kAskCharacterData = 0xBECA5D35;      // CharacterCreationRequestPlayerCharacterDataMessage
const uint32_t kCharacterData = 0xA5451D27;         // CharacterCreationResponsePlayerCharacterDataMessage
GAME uintptr_t kCharacterDataMessage = 0x144B2BA43;  // makes one (0x68 bytes)
GAME uintptr_t kCreatorDispatcher = 0x142907268;     // pointer to the dispatcher these messages go through
GAME uintptr_t kMessageDestroy = 0x1438BBD35;        // void(message): a message that was not sent over the network
static ClientPartyHandlerFn g_creator_holder = nullptr;

static int g_creator_logged = 0;

// A player's own character, made in its own game: in a new game the character creator's first screens
// (race, class, difficulty) come before the prologue loads, and the level's question for the player's
// character is then answered without a name. The head screen in the prologue makes the face record
// and, when the player accepts, gives the character its name. The DLL keeps the character then, as the
// player's character for co-op (see load_my_character).
static ULONGLONG g_named_at = 0;      // when it was first seen with a name and a face

// The character made, waiting for its build (see capture_my_build).
static CustomCharacter g_new_character;
static Blob g_new_face;
static bool g_have_new = false;
static ULONGLONG g_build_deadline = 0;
const ULONGLONG kBuildWait = 20000;  // without a build by then, the character is kept without one
const ULONGLONG kProbeWait = 150000; // ANCHOR_BUILD_PROBE: the prologue goes on that long first

static ULONGLONG g_face_probe_next = 0;

static uint32_t blob_hash(const Blob& blob) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < blob.size; i++) hash = (hash ^ (uint8_t)blob.data[i]) * 16777619u;
    return hash;
}

// Host: a new game's character. A loaded save's comes with the level (the character data answer
// above), but a new game names its character in the middle of the prologue, with no level load after
// it: without this the host would tell guests it plays no campaign. Whenever the creator's holder has a
// named character with a face that is not the one kept, it becomes the campaign's.
static ULONGLONG g_host_named_at = 0;

static void keep_host_character() {
    const char* name = field<const char*>(g_holder, kHolderName);
    const GameVector* records = (const GameVector*)(g_holder + 0x48);
    if (!name || !name[0] || records->end - records->begin < kFaceRecord) {
        g_host_named_at = 0;
        return;
    }
    CustomCharacter character = {};
    memcpy(character.values, g_holder + kHolderValues, sizeof character.values);
    memcpy(character.more, g_holder + kHolderMore, sizeof character.more);
    strncpy(character.name, name, sizeof character.name - 1);
    EnterCriticalSection(&g_lock);
    bool kept = g_have_character && memcmp(&g_character, &character, sizeof character) == 0;
    LeaveCriticalSection(&g_lock);
    if (kept) {
        g_host_named_at = 0;
        return;
    }
    // The name is given just before the face is baked; a second later both are done.
    ULONGLONG now = GetTickCount64();
    if (!g_host_named_at) g_host_named_at = now;
    if (now < g_host_named_at + 1000) return;
    g_host_named_at = 0;
    EnterCriticalSection(&g_lock);
    g_character = character;
    g_have_character = true;
    LeaveCriticalSection(&g_lock);
    log_line("the campaign's character is now %s (%d %d %d %d %d %d), from the character creator", character.name,
             character.values[0], character.values[1], character.values[2], character.values[3], character.values[4],
             character.values[5]);
}

// Called often on the game's main thread.
void keep_new_character() {
    if (g_host && g_holder) keep_host_character();
    if (g_host || g_joined || !g_holder) return;
    ULONGLONG now = GetTickCount64();
    if (g_creating && !g_have_new) {
        const char* name = field<const char*>(g_holder, kHolderName);
        const GameVector* records = (const GameVector*)(g_holder + 0x48);
        if (!name || !name[0] || records->end - records->begin < kFaceRecord) {
            g_named_at = 0;
            return;
        }
        // The name is given just before the face is baked, in one call; a second later both are done.
        if (!g_named_at) g_named_at = now;
        if (now < g_named_at + 1000) return;
        CustomCharacter character = {};
        memcpy(character.values, g_holder + kHolderValues, sizeof character.values);
        memcpy(character.more, g_holder + kHolderMore, sizeof character.more);
        strncpy(character.name, name, sizeof character.name - 1);
        Blob face = {};
        if (!flatten_record(records->begin, face)) {
            g_creating = false;
            log_line("the new character %s has a face too large to keep", character.name);
            return;
        }
        char id[33];
        character_id(character, id);
        if (!g_have_campaign) {
            g_creating = false;
            log_line("a new character %s (%s) was made, but no host told this game its campaign: not kept", character.name, id);
            free(face.data);
            return;
        }
        if (!g_build_probe) g_creating = false;
        free(g_new_face.data);
        g_new_character = character;
        g_new_face = face;
        g_have_new = true;
        g_build_deadline = now + (g_build_probe ? kProbeWait : kBuildWait);
        EnterCriticalSection(&g_lock);
        g_build_stage = kBuildWanted;
        LeaveCriticalSection(&g_lock);
        log_line("your new character %s has a name and a face: now its build", character.name);
        return;
    }
    if (!g_have_new) return;
    if (g_build_probe && now >= g_face_probe_next) {
        // Diagnostics: whether the face record still changes after the name was given.
        g_face_probe_next = now + 5000;
        const GameVector* records = (const GameVector*)(g_holder + 0x48);
        Blob later = {};
        if (records->end - records->begin >= kFaceRecord && flatten_record(records->begin, later))
            log_line("probe: the face record is %u bytes, hash %08x (at the name: %u bytes, hash %08x)", later.size,
                     blob_hash(later), g_new_face.size, blob_hash(g_new_face));
        free(later.data);
    }
    EnterCriticalSection(&g_lock);
    bool taken = g_build_stage == kBuildTaken;
    LeaveCriticalSection(&g_lock);
    if (g_build_probe ? now < g_build_deadline : !taken && now < g_build_deadline) return;
    g_creating = false;
    g_have_new = false;
    EnterCriticalSection(&g_lock);
    Blob build = g_new_build;
    g_new_build = {};
    g_build_stage = kBuildIdle;
    LeaveCriticalSection(&g_lock);
    if (!build.data) log_line("your new character got no build in time: it starts from its blueprint");
    build.ready = true;
    CustomCharacter character = g_new_character;
    Blob face = g_new_face;
    g_new_face = {};
    {
        // The face as it is now, in case the game was still working on it when the name was given.
        const GameVector* records = (const GameVector*)(g_holder + 0x48);
        Blob now_face = {};
        if (records->end - records->begin >= kFaceRecord && flatten_record(records->begin, now_face)) {
            bool same = now_face.size == face.size && memcmp(now_face.data, face.data, face.size) == 0;
            log_line("the new character's face %s since the name was given (%u bytes, hash %08x)", same ? "is unchanged" : "CHANGED",
                     now_face.size, blob_hash(now_face));
            free(face.data);
            face = now_face;
        }
    }
    char id[33];
    character_id(character, id);
    wchar_t path[MAX_PATH];
    bool kept = my_character_path(path) && write_character(path, character, face, build);
    log_line("%s your new character %s (%s; class %d, subclass %d, gender %d, race %d), face of %u bytes, build of %u bytes",
             kept ? "kept" : "could NOT keep", character.name, id, character.values[0], character.values[1], character.values[3],
             character.values[4], face.size, build.size);
    EnterCriticalSection(&g_lock);
    g_mine = character;
    free(g_my_face.data);
    g_my_face = face;
    free(g_my_build.data);
    g_my_build = build;
    g_have_mine = true;
    g_mine_taken = false;
    LeaveCriticalSection(&g_lock);
    if (g_join_address[0]) {
        // The game cannot go from its own level to a server elsewhere (it crashes on the way): back to
        // the main menu first, and from there to the host (see ui_state_changed_hook).
        log_line("going back to the main menu, to connect to %s from there", g_join_address);
        g_connect_at_menu = true;
        post_exit_to_menu();
    }
}

static uintptr_t creator_holder_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    g_holder = (char*)self - 0x68;
    if (!g_host && !g_joined && category == kCreatorCategory && type == kCharacterData) {
        const char* name = field<const char*>(message, 0x40);
        bool unnamed = !name || !name[0];
        // The title screen's level is answered with nothing (class -1), a loaded save with a name.
        bool creating = unnamed && field<int32_t>(message, 0x28) != -1;
        if (creating && !g_creating) log_line("a new character is being made: it will be kept once it has a name and a face");
        g_creating = creating;
        g_named_at = 0;
    }
    if (g_trace && category == kCreatorCategory && g_creator_logged++ < 400) {
        char* holder = (char*)self - 0x68;
        const GameVector* records = (const GameVector*)(holder + 0x48);
        log_line("creator message %08x: +0x28 %d %d %d %d %d %d +0x48 %08x; holder %p values %d %d %d %d %d %d, %d face records",
                 type, field<int32_t>(message, 0x28), field<int32_t>(message, 0x2C), field<int32_t>(message, 0x30),
                 field<int32_t>(message, 0x34), field<int32_t>(message, 0x38), field<int32_t>(message, 0x3C),
                 field<uint32_t>(message, 0x48), holder, field<int32_t>(holder, 8), field<int32_t>(holder, 0xC),
                 field<int32_t>(holder, 0x10), field<int32_t>(holder, 0x14), field<int32_t>(holder, 0x18),
                 field<int32_t>(holder, 0x1C), (int)((records->end - records->begin) / kFaceRecord));
    }
    // The title screen's level gets an empty answer (no save loaded): only a named character is kept.
    if (g_host && category == kCreatorCategory && type == kCharacterData && field<const char*>(message, 0x40) &&
        field<const char*>(message, 0x40)[0]) {
        CustomCharacter character = {};
        memcpy(character.values, (char*)message + 0x28, sizeof character.values);
        memcpy(character.more, (char*)message + 0x48, sizeof character.more);
        const char* name = field<const char*>(message, 0x40);
        if (name) strncpy(character.name, name, sizeof character.name - 1);
        EnterCriticalSection(&g_lock);
        g_character = character;
        g_have_character = true;
        LeaveCriticalSection(&g_lock);
        log_line("the save's character: %s (%d %d %d %d %d %d)", character.name, character.values[0], character.values[1],
                 character.values[2], character.values[3], character.values[4], character.values[5]);
    }
    uintptr_t result = g_creator_holder(self, message);
    if (!g_host && g_joined && category == kCreatorCategory && type == kAskCharacterData) {
        EnterCriticalSection(&g_lock);
        CustomCharacter character = g_character;
        bool have = g_have_character;
        LeaveCriticalSection(&g_lock);
        if (have) {
            // The face record first: the game looks it up when the character spawns, or on the
            // "ready" that follows this question.
            EnterCriticalSection(&g_lock);
            install_face((char*)self - 0x68);
            LeaveCriticalSection(&g_lock);
            alignas(16) uint8_t answer[0x100] = {};
            ((void (*)(void*))kCharacterDataMessage)(answer);
            memcpy(answer + 0x28, character.values, sizeof character.values);
            memcpy(answer + 0x48, character.more, sizeof character.more);
            ((void (*)(void*, const char*, unsigned))kStringAssign)(answer + 0x40, character.name,
                                                                   (unsigned)strlen(character.name));
            ((void (*)(void*, void*))kPostMessage)(*(void**)kCreatorDispatcher, answer);
            ((void (*)(void*))kStringRelease)(answer + 0x40);  // as the game's own answer does
            ((void (*)(void*))kMessageDestroy)(answer);
            log_line("the game asked for the player's character: given the host's, %s", character.name);
        } else {
            log_line("the game asked for the player's character before the host sent it");
        }
    }
    return result;
}

// Setup: the creator holder's answers, and on a guest the experiment ANCHOR_BUILD_PROBE=1.
void install_creator() {
    g_creator_holder = (ClientPartyHandlerFn)kCreatorHolderHandler;
    if ((uintptr_t)((void**)kCreatorHolderMethods)[0] != kCreatorHolderHandler ||
        !replace_method(kCreatorHolderMethods, 0, (void*)creator_holder_hook))
        log_line("cannot watch the character creator's data: guests will see the host's character without a body");
    if (!g_host) {
        char probe[8] = "";
        g_build_probe = GetEnvironmentVariableA("ANCHOR_BUILD_PROBE", probe, sizeof probe) && probe[0] == '1';
    }
}

// The main menu's UI graph starts a new game, and with it the character creator, on its entry node
// "Start new Game", which its New Game choice reaches. A guest without a character of its own in the
// host's campaign is sent there at once.
const char kStartMenuGraph[] = "UI/Flow/Graph/PRE/PRE_StartMenu_Graph";

void open_creator() {
    if (!g_open_creator || !g_ui_graph_event) return;
    g_open_creator = false;
    void* entity = nullptr;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_ui_graph_count && !entity; i++)
        if (strcmp(ui_graph_name(g_ui_graphs[i]), kStartMenuGraph) == 0) entity = g_ui_graphs[i];
    LeaveCriticalSection(&g_lock);
    if (!entity || !field<uint8_t>(entity, kUiGraphRunning)) {
        log_line("the main menu is not there: choose New Game to make your character");
        return;
    }
    // As the menu's own New Game does: the menu goes away, then the new game starts.
    static const char* const kNodes[] = {"HideStartMenu", "Start new Game"};
    for (const char* node : kNodes) {
        alignas(16) uint8_t event[0x40] = {};
        field<uint32_t>(event, 8) = event_id(node);
        g_ui_graph_event(entity, event);
    }
    log_line("the character creator was opened");
}

}  // namespace anchor
