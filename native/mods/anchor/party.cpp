// Host: each guest gets a party member to control; switching members; the party's update.

#include "party.h"
#include "backpack.h"
#include "bodies.h"
#include "characters.h"
#include "creator.h"
#include "log.h"
#include "net.h"
#include "paperdoll.h"
#include "rules.h"
#include "screens.h"

namespace anchor {

// The campaign's server has a party manager. Each member of the party (the Inquisitor and the
// companions) has a slot; a companion's character is driven by an AI player of the server. In single
// player the local player switches characters by queueing a request that the party manager carries
// out in its update: the requester gets the member's character and the AI player is put aside.
// A guest that connects gets a player of its own on the server, with no character, and its screen
// stays black: the level faded the game in before it arrived. So, for every guest that has entered
// the level, the host's DLL:
//   1. queues a switch of the guest's player to the first companion that an AI player drives;
//   2. undoes what that switch does to the host: the switch makes that member the party leader (whom
//      the companions follow) and tells every client it is selected (the camera follows it);
//   3. marks the member as the guest's and queues the notice that tells the guest's client which
//      member is its own;
//   4. once that notice is sent, tells the guest's client to fade the game in.
// It all runs in the party manager's update, on the server's thread, where the game itself does it.

GAME uintptr_t kPartyUpdateMethods = 0x141E4DEB0;  // method table at party manager +0x180
GAME uintptr_t kPartyUpdate = 0x1433A5314;         // entry 2: void(party manager + 0x180)
const int kPartyUpdateSlot = 2;
const int kPartyUpdateOffset = 0x180;
GAME uintptr_t kConnectionOf = 0x143B64C6E;   // connection*(connections, player)
GAME uintptr_t kSendMessage = 0x143B72DFF;    // void(connection, message)
GAME uintptr_t kSelectedMessage = 0x144B05556;  // makes a PartyManagerPartyMemberSelectedMessage; +0x40 member id
GAME uintptr_t kFadeMessage = 0x144BE09D1;      // makes a NetworkScreenFadeMessage; +0x40 seconds, +0x44 1 = to black,
                                                 // +0x45 1 = also the input block (the client fades the screen and the UI)
GAME uintptr_t kMessageRelease = 0x143C67DC9;   // void(message)
const int kLeader = 0x5C0;          // the leader's slot
const int kSwitchQueue = 0x640;     // vector of {player, slot index}
const int kSpawnNoticeQueue = 0x660;  // vector of {player, slot}: "member spawned" notices to send
// Member slot fields.
const int kSlotCharacter = 0x08;  // weak reference: pointer to a pointer to character + 8
const int kSlotHuman = 0x20;      // the human player that controls the member
const int kSlotOwner = 0x38;      // player id sent in "member spawned": the client whose id it is takes it as its own
// Server player and character fields.
const int kPlayerId = 0x38;
const int kPlayerEntered = 0x155E;  // set once the player's client was told it is in the game
const int kPlayerList = 0x260;      // in the player list object: vector of players
const int kSpareAis = 0x5C8;          // in the party manager: vector of AI players without a character
const int kNotified = 0x608;          // in the party manager: vector of human players told about the party
GAME uintptr_t kSetCharacter = 0x143BAA52F;    // void(player, character or null)
GAME uintptr_t kEnterCharacter = 0x143B9C403;  // void(player, character): the player takes control of it
GAME uintptr_t kPartyHandlerMethods = 0x141E4DEA0;  // method table at party manager +0x178
GAME uintptr_t kPartyHandler = 0x1433A15ED;         // entry 0: (party manager + 0x178, message)
const int kPartyHandlerOffset = 0x178;
const uint32_t kServerPlayerCategory = 0xF3C93DD3;
const uint32_t kPartyCategory = 0x99B68D58;
const uint32_t kRequestSwitch = 0x3E1DD5EE;  // PartyManagerRequestPartyMemberSwitchMessage: +0x40 member id
const int kMessageConnection = 0x28;          // in a message from a client: the server connection it came by
const int kConnectionPlayer = 0xB78;          // in a server connection: its player
const uint32_t kServerPlayerDestroy = 0xE0BFD57A;  // ServerPlayerDestroyMessage, player at +0x28
GAME uintptr_t kPlayerLeaving = 0x143BA4C46;   // (player): marks it as leaving
GAME uintptr_t kCloseConnection = 0x143B66204; // (manager, connection, reason, text): takes it off the list, destroys it
const int kConnectionManager = 0xB70;            // server connection: the manager that lists it
const ULONGLONG kGuestSilence = 20000;             // ms without a packet after which a guest is taken as gone
// What the party manager sends when the party has spawned (0x1433995D2), which a guest that joins
// later never received: without it the guest's game shows no HUD.
GAME uintptr_t kQueueSpawnNotices = 0x1433A92F5;  // void(party, player): "member spawned" of every member to that player
// A player that joins a campaign has no team (0), and giving it a character first sets the
// character to the player's team, so the member would leave the party's team (1): the guest gets the
// character's team before.
GAME uintptr_t kSetTeam = 0x143BAAB1A;  // void(player, team): sets the team, its character's, and replicates it
const int kPlayerTeam = 0x13AC;
const int kCharacterTeam = 0x12C;
GAME uintptr_t kSendMakeup = 0x1433A98E3;         // void(party): the party's makeup to every notified player
GAME uintptr_t kAllSpawnedMessage = 0x144B0517D;  // makes PartyManagerAllPartyMembersSpawnedMessage; +0x40, +0x44 counts
GAME uintptr_t kSwitchingMessage = 0x144B05595;   // makes PartyManagerPartyMemberSwitchingChangedMessage; +0x40 allowed
const int kMemberInfos = 0x1E0;                    // in the party manager: vector of member slot pointers
GAME uintptr_t kRunSwitches = 0x1433ACBB4;        // void(party): carries out the switch queue, then empties it

// Removes the 16-byte entries whose first half is `first`.
static void drop_pairs(Vector* vector, uint64_t first) {
    char* out = vector->begin;
    for (char* at = vector->begin; at < vector->end; at += 16) {
        if (((uint64_t*)at)[0] == first) continue;
        if (out != at) memcpy(out, at, 16);
        out += 16;
    }
    vector->end = out;
}

static void drop_pointer(Vector* vector, void* value) {
    char* out = vector->begin;
    for (char* at = vector->begin; at < vector->end; at += 8) {
        if (*(void**)at == value) continue;
        if (out != at) memcpy(out, at, 8);
        out += 8;
    }
    vector->end = out;
}

static bool holds_pair(const Vector* vector, uint64_t first, uint64_t second) {
    for (const char* at = vector->begin; at < vector->end; at += 16)
        if (((const uint64_t*)at)[0] == first && ((const uint64_t*)at)[1] == second) return true;
    return false;
}

void* slot_character(void* slot) {
    void** reference = field<void**>(slot, kSlotCharacter);
    if (!reference || !*reference) return nullptr;
    return (char*)*reference - 8;
}

void* connection_of(void* player) {
    void* connections = field<void*>(server_globals(), 0x68);
    return connections ? ((void* (*)(void*, void*))kConnectionOf)(connections, player) : nullptr;
}

// Tells one connection (and, with `local`, the server itself) that a member is selected.
void send_selected(void* connection, bool local, uint32_t member) {
    alignas(16) uint8_t message[0x100] = {};
    ((void (*)(void*))kSelectedMessage)(message);
    field<uint32_t>(message, 0x40) = member;
    if (local) ((void (*)(void*, void*))kPostMessage)((char*)server_globals() + 8, message);
    if (connection) ((void (*)(void*, void*))kSendMessage)(connection, message);
    ((void (*)(void*))kMessageRelease)(message);
}

// The party's makeup (+0x1E0: the slots in the party, as the clients list them) with a temporary guest slot
// in or out (see spawn_in_empty_slot). The hub leaves only the Inquisitor in it, so the clients would not list
// the guest's character: no face, no portrait. It has room for four in place.
void list_member(char* party, char* slot, bool in) {
    Vector& infos = field<Vector>(party, kMemberInfos);
    char** at = (char**)infos.begin;
    char** end = (char**)infos.end;
    while (at < end && *at != slot) at++;
    if (in && at == end) {
        if (infos.end + 8 > infos.capacity) {
            log_line("hub: the party's makeup has no room for slot %p", slot);
            return;
        }
        *(char**)infos.end = slot;
        infos.end += 8;
    } else if (!in && at < end) {
        memmove(at, at + 1, (char*)end - (char*)(at + 1));
        infos.end -= 8;
    } else {
        return;
    }
    ((void (*)(void*))kSendMakeup)(party);  // to every notified player
}

// The party state a client gets when the party spawns, sent to one guest.
static void send_party_state(char* party, void* player, void* connection) {
    // The makeup goes to the notified players: for this call, the guest alone.
    Vector& notified = field<Vector>(party, kNotified);
    Vector saved = notified;
    void* only[1] = {player};
    notified = {(char*)only, (char*)(only + 1), (char*)(only + 1)};
    ((void (*)(void*))kSendMakeup)(party);
    notified = saved;

    Vector& infos = field<Vector>(party, kMemberInfos);
    uint32_t members = (uint32_t)((infos.end - infos.begin) / 8), complete = 0;
    for (char* at = infos.begin; at < infos.end; at += 8) {
        void* slot = *(void**)at;
        complete += field<uint32_t>(slot, 0) == 3 && field<uint32_t>(slot, 4) == 3 &&
                    field<uint32_t>(slot, kSlotId) == field<uint32_t>(slot, kSlotId + 4);
    }
    alignas(16) uint8_t message[0x100] = {};
    ((void (*)(void*))kAllSpawnedMessage)(message);
    field<uint32_t>(message, 0x40) = members;
    field<uint32_t>(message, 0x44) = complete;
    ((void (*)(void*, void*))kSendMessage)(connection, message);
    ((void (*)(void*))kMessageRelease)(message);

    alignas(16) uint8_t switching[0x100] = {};
    ((void (*)(void*))kSwitchingMessage)(switching);
    field<uint8_t>(switching, 0x40) = 1;
    ((void (*)(void*, void*))kSendMessage)(connection, switching);
    ((void (*)(void*))kMessageRelease)(switching);

    log_line("guest player %p was sent the party: %u members, %u complete", player, members, complete);
}

static void send_fade_in(void* connection, float seconds) {
    alignas(16) uint8_t message[0x100] = {};
    ((void (*)(void*))kFadeMessage)(message);
    field<float>(message, 0x40) = seconds;
    field<uint8_t>(message, 0x44) = 0;
    field<uint8_t>(message, 0x45) = 1;
    ((void (*)(void*, void*))kSendMessage)(connection, message);
    ((void (*)(void*))kStringRelease)(message + 0x48);
    ((void (*)(void*))kMessageRelease)(message);
}

// Host: the character a guest brought, if its whole face came. Call with g_lock held.
static GuestCharacter* brought_character(void* player, bool* coming) {
    void* connection = connection_of(player);
    if (coming) *coming = false;
    if (!connection) return nullptr;
    const sockaddr_in& peer = field<sockaddr_in>(connection, kConnectionPeer);
    GuestCharacter* guest = guest_character(peer);
    bool whole = guest && guest->face.ready && guest->build.ready;
    if (guest && coming) *coming = !whole;
    return whole && guest->face.size ? guest : nullptr;
}

Guest g_guests[8];
int g_guest_count = 0;
static bool g_no_free_member_logged = false;
// The companion whose member id a guest's character takes in an empty slot: the last one a guest's
// character replaced here, else Varric (8), in the party from the prologue on.
static uint32_t g_last_companion = 8;
const uint32_t kCassandraMember = 1;  // the prologue needs her own character for its scripted orders
static ULONGLONG g_party_up_since = 0;  // when this level's party came up
const ULONGLONG kPartySettle = 8000;      // wait for the level's own spawns before using an empty slot

// ANCHOR_HUB_MEMBER: the member id for a temporary guest slot, instead of the last one replaced (tests).
static uint32_t temporary_member(char* party) {
    char text[16] = "";
    uint32_t preferred = g_last_companion;
    if (GetEnvironmentVariableA("ANCHOR_HUB_MEMBER", text, sizeof text)) preferred = (uint32_t)atoi(text);
    const uint32_t candidates[] = {preferred, 8, 7};  // Varric and Solas
    Vector& slots = field<Vector>(party, kSlots);
    for (uint32_t member : candidates) {
        if (member == kInquisitorMember || member == kCassandraMember || member == UINT32_MAX) continue;
        bool used = false;
        for (char* slot = slots.begin; slot < slots.end; slot += kSlotSize)
            used |= field<uint32_t>(slot, kSlotId) == member || field<uint32_t>(slot, kSlotWantedId) == member;
        if (!used) return member;
    }
    return UINT32_MAX;
}
typedef void (*PartyUpdateFn)(void* self);
static PartyUpdateFn g_party_update = nullptr;

Guest* find_guest(void* player) {
    for (int i = 0; i < g_guest_count; i++)
        if (g_guests[i].player == player) return &g_guests[i];
    return nullptr;
}

static bool has_save_character(void* player) {
    void* connection = connection_of(player);
    if (!connection) return false;
    const sockaddr_in& peer = field<sockaddr_in>(connection, kConnectionPeer);
    EnterCriticalSection(&g_lock);
    bool sent = false;
    for (int i = 0; i < g_sent_character_count && !sent; i++)
        sent = g_sent_character[i].sin_addr.s_addr == peer.sin_addr.s_addr && g_sent_character[i].sin_port == peer.sin_port;
    LeaveCriticalSection(&g_lock);
    return sent;
}

// On the opening bridge Cassandra is the only companion. Leave her in control of
// her character until the game adds other companions, even if a guest has joined.
static bool only_cassandra(const Vector& slots) {
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        if (field<uint32_t>(slot, kSlotState) != 3) continue;
        uint32_t member = field<uint32_t>(slot, kSlotId);
        if (member == kInquisitorMember || member == kCassandraMember) continue;
        int index = field<int>(slot, kSlotIndex);
        if (index >= 0 && index < kBodies && g_bodies[index].temporary_slot) continue;
        return false;
    }
    return true;
}

// A companion's slot driven by an AI player, or null.
static void* free_member(char* party, void* player) {
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        if (field<uint32_t>(slot, kSlotId) == kCassandraMember && only_cassandra(slots)) continue;
        if (field<uint32_t>(slot, 0) != 3 || field<uint32_t>(slot, 4) != 3 || field<void*>(slot, kSlotHuman)) continue;
        bool reserved = false;
        for (int i = 0; i < g_guest_count; i++)
            reserved |= g_guests[i].slot == slot && (g_guests[i].stage == kWaitingFace || g_guests[i].stage == kWaitingBody);
        int index = field<int>(slot, kSlotIndex);
        if (reserved || (index >= 0 && index < kBodies && (g_bodies[index].wanted || g_bodies[index].leaving))) continue;
        if (field<uint32_t>(slot, kSlotId) == kInquisitorMember && !has_save_character(player)) continue;
        void* character = slot_character(slot);
        void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
        if (driver && field<uint8_t>(driver, kPlayerIsAi)) return slot;
    }
    return nullptr;
}

static bool is_player(void* player) {
    void* players = field<void*>(server_globals(), 0x60);
    if (!players || !player) return false;
    Vector& list = field<Vector>(players, kPlayerList);
    for (char* at = list.begin; at < list.end; at += 8)
        if (*(void**)at == player) return true;
    return false;
}

// The owner of each member slot, kept across a switch: the game's switch and the hand-over of a character
// can clear one, but who owns a member must not change when somebody else drives it.
struct Owners {
    uint64_t value[16];
    int count;
};

static Owners save_owners(char* party) {
    Owners owners = {};
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end && owners.count < 16; slot += kSlotSize)
        owners.value[owners.count++] = field<uint64_t>(slot, kSlotOwner);
    return owners;
}

static void restore_owners(char* party, const Owners& owners) {
    Vector& slots = field<Vector>(party, kSlots);
    int i = 0;
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end && i < owners.count; slot += kSlotSize, i++)
        if (field<uint64_t>(slot, kSlotOwner) != owners.value[i]) {
            log_line("party member %u lost its owner %llx: given back", field<uint32_t>(slot, kSlotId),
                     (unsigned long long)owners.value[i]);
            field<uint64_t>(slot, kSlotOwner) = owners.value[i];
        }
}

// Gives the guest's member back to the AI player that drove it, and forgets that the guest had it.
// Call on the server's thread, while the guest's player still exists.
static void return_member(char* party, Guest& guest, const char* why) {
    drop_pairs(&field<Vector>(party, kSwitchQueue), (uint64_t)guest.player);
    drop_pairs(&field<Vector>(party, kSpawnNoticeQueue), (uint64_t)guest.player);
    Owners owners = save_owners(party);
    void* character = slot_character(guest.slot);
    bool had = character && field<void*>(guest.player, kPlayerCharacter) == character;
    if (had) ((void (*)(void*, void*))kSetCharacter)(guest.player, nullptr);
    // The member goes back when nobody drives it, also if the game already took it from the guest.
    bool given = false;
    if (character && !field<void*>(character, kCharacterPlayer) && guest.ai && is_player(guest.ai) &&
        !field<void*>(guest.ai, kPlayerCharacter)) {
        ((void (*)(void*, void*))kEnterCharacter)(guest.ai, character);
        drop_pointer(&field<Vector>(party, kSpareAis), guest.ai);
        given = true;
    }
    if (field<void*>(guest.slot, kSlotHuman) == guest.player) field<void*>(guest.slot, kSlotHuman) = nullptr;
    restore_owners(party, owners);
    if (guest.owned && field<uint64_t>(guest.owned, kSlotOwner) == field<uint64_t>(guest.player, kPlayerId))
        field<uint64_t>(guest.owned, kSlotOwner) = guest.owned_before;
    if (guest.body >= 0 && g_bodies[guest.body].wanted) {
        g_bodies[guest.body].wanted = false;
        g_bodies[guest.body].leave = true;
        log_line("party member %u (slot %d) will be itself again", g_bodies[guest.body].member, guest.body);
    }
    // The switch added the guest to the players the party tells about changes. The game takes a player
    // off that list when it removes the member it owns; the member is not removed here, so this does it.
    Vector& notified = field<Vector>(party, kNotified);
    int listed = 0;
    for (char* at = notified.begin; at < notified.end; at += 8) listed += *(void**)at == guest.player;
    drop_pointer(&notified, guest.player);
    log_line("guest player %p %s: party member %u %s%s", guest.player, why, field<uint32_t>(guest.slot, kSlotId),
             given ? "goes back to its AI" : had ? "is left without a driver" : "was not driven by it",
             listed ? "; taken off the party's player list" : "");
    guest.stage = kReturned;
}

// Gives a guest the member of its slot (the slot's character, driven by an AI player until now).
static void give_member(char* party, Guest& guest) {
    void* player = guest.player;
    void* slot = guest.slot;
    guest.frames = 0;
    void* character = slot_character(slot);
    void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
    // A slot's character made again while the guest's player has none may be given to that player by
    // the game itself, as it spawns it.
    bool already = driver == player && field<void*>(player, kPlayerCharacter) == character;
    void* ai = already ? nullptr : driver;
    if (!character || (!already && (!ai || !field<uint8_t>(ai, kPlayerIsAi)))) {
        log_line("guest player %p: party member %u has no character driven by the AI: nothing given", player, field<uint32_t>(slot, kSlotId));
        guest.stage = kGaveUp;
        return;
    }
    // The notices about this member carry its owner: the guest's client takes it as its own.
    guest.owned = slot;
    guest.owned_before = field<uint64_t>(slot, kSlotOwner);
    field<uint64_t>(slot, kSlotOwner) = field<uint64_t>(player, kPlayerId);
    void* connection = connection_of(player);
    if (connection) send_party_state(party, player, connection);
    ((void (*)(void*, int))kSetTeam)(player, field<int>(character, kCharacterTeam));
    bool given = already || ((bool (*)(void*, void*, void*, bool))kAssignMember)(party, player, slot, true);
    // The AI player was put aside to be deleted in the next update; it is kept, to take the member
    // back when the guest leaves.
    if (ai) drop_pointer(&field<Vector>(party, kSpareAis), ai);
    guest.ai = ai;
    if (given && !holds_pair(&field<Vector>(party, kSpawnNoticeQueue), (uint64_t)player, (uint64_t)slot))
        ((void (*)(void*, void*))kQueueSpawnNotices)(party, player);
    guest.stage = given ? kNoticing : kGaveUp;
    log_line("guest player %p %s party member %u (slot %u); its team is now %d", player, given ? "controls" : "could not be given",
             field<uint32_t>(slot, kSlotId), field<uint32_t>(slot, kSlotIndex), field<int>(player, kPlayerTeam));
}

static void party_before(char* party) {
    void* players = field<void*>(server_globals(), 0x60);
    if (!players) return;
    void* host = ((void* (*)(void*))kFirstHuman)(players);
    Vector& list = field<Vector>(players, kPlayerList);
    // A guest whose game stopped sending: its member goes back to the AI. Its player stays without
    // one: a copy of the game that connects again from the same address gets a new player (the
    // server then deletes the old one), so a packet from that address says nothing about the old one.
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.stage == kReturned || guest.stage == kGaveUp) continue;
        void* connection = is_player(guest.player) ? connection_of(guest.player) : nullptr;
        ULONGLONG silent = connection ? silent_for(field<sockaddr_in>(connection, kConnectionPeer)) : kGuestSilence;
        if (silent >= kGuestSilence) return_member(party, guest, "stopped answering");
    }
    // The server keeps the connection of a guest whose game died, sending to it for hours, and a host
    // that then changes regions or loads a save waits for that connection forever on the loading
    // screen. A few seconds after its member went back, the host closes it the way the server closes
    // every connection when it shuts down: the player is marked as leaving, and the connection is taken
    // off the list and destroyed.
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.dropped || (guest.stage != kReturned && guest.stage != kGaveUp)) continue;
        void* connection = is_player(guest.player) ? connection_of(guest.player) : nullptr;
        if (!connection || silent_for(field<sockaddr_in>(connection, kConnectionPeer)) < kGuestSilence + 5000) continue;
        void* manager = field<void*>(connection, kConnectionManager);
        if (!manager) continue;
        guest.dropped = true;
        log_line("guest player %p: its connection is closed, as its game stopped answering", guest.player);
        ((void (*)(void*))kPlayerLeaving)(guest.player);
        ((void (*)(void*, void*, int, const char*))kCloseConnection)(manager, connection, 0, "The guest stopped answering");
    }
    // Forget guests that left.
    for (int i = 0; i < g_guest_count;) {
        bool present = false;
        for (char* at = list.begin; at < list.end; at += 8) present |= *(void**)at == g_guests[i].player;
        if (present) {
            i++;
            continue;
        }
        log_line("guest player %p left", g_guests[i].player);
        g_guests[i] = g_guests[--g_guest_count];
    }
    for (char* at = list.begin; at < list.end; at += 8) {
        void* player = *(void**)at;
        if (!player || player == host || field<uint8_t>(player, kPlayerIsAi) || !field<uint8_t>(player, kPlayerEntered) ||
            field<void*>(player, kPlayerCharacter) || find_guest(player))
            continue;
        if (g_guest_count == (int)(sizeof g_guests / sizeof g_guests[0])) return;
        void* slot = free_member(party, player);
        int empty_index = -1;
        bool temporary_slot = false;
        if (!slot && g_party_up_since > g_server_stopped_at && GetTickCount64() >= g_party_up_since + kPartySettle) {
            // Without an available companion, make the guest character in an unused slot.
            EnterCriticalSection(&g_lock);
            bool own = brought_character(player, nullptr) != nullptr;
            LeaveCriticalSection(&g_lock);
            if (own) slot = empty_party_slot(party, &empty_index);
            temporary_slot = slot != nullptr;
        }
        if (!slot) {
            if (!g_no_free_member_logged) log_line("guest player %p entered, but no companion is free for it", player);
            g_no_free_member_logged = true;
            continue;
        }
        Guest& guest = g_guests[g_guest_count++];
        guest = {player, slot, nullptr, nullptr, 0, kWaitingFace, 0, -1, 0, false, false, temporary_slot};
        if (temporary_slot)
            log_line("guest player %p gets the empty slot %d, made for its own character", player, empty_index);
        else
            log_line("guest player %p entered: it gets party member %u's slot (%u)", player, field<uint32_t>(slot, kSlotId),
                     field<uint32_t>(slot, kSlotIndex));
    }
    // A guest that brought its own character gets it, in the slot it was given, once its face came and
    // the slot's character was made again; one without gets the companion.
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.stage == kWaitingFace) {
            bool coming;
            EnterCriticalSection(&g_lock);
            GuestCharacter* own = brought_character(guest.player, &coming);
            LeaveCriticalSection(&g_lock);
            int index = guest.temporary_slot ? (int)(((char*)guest.slot - field<Vector>(party, kSlots).begin) / kSlotSize)
                                             : field<int>(guest.slot, kSlotIndex);
            if (own && index >= 0 && index < kBodies) {
                uint32_t member = guest.temporary_slot ? temporary_member(party) : field<uint32_t>(guest.slot, kSlotId);
                if (guest.temporary_slot && member == UINT32_MAX) {
                    // The level is changing its lineup. Choose a slot again on the next update.
                    g_guests[i--] = g_guests[--g_guest_count];
                    continue;
                }
                Body& body = g_bodies[index];
                body = {};
                body.wanted = true;
                body.member = member;
                if (!guest.temporary_slot) g_last_companion = body.member;
                body.cache_id = build_key(own->character);
                body.head_id = 1 + index;
                body.character = own->character;
                body.own = own;
                if (g_body_build_from_file) {
                    load_debug_build(body);
                } else if (own->build.size && (body.build = (char*)malloc(own->build.size))) {
                    // The guest character's own build (see capture_my_build), or the one this host kept.
                    memcpy(body.build, own->build.data, own->build.size);
                    body.build_size = own->build.size;
                }
                guest.body = index;
                guest.stage = kWaitingBody;
                guest.frames = 0;
                body.temporary_slot = guest.temporary_slot;
                if (!guest.temporary_slot) {
                    ask_new_look(party, (char*)guest.slot);
                } else if (!spawn_in_empty_slot((char*)guest.slot, index, body.member)) {
                    free(body.build);
                    body = {};
                    guest.stage = kGaveUp;
                    log_line("guest player %p: its character cannot be made in this empty slot", guest.player);
                    continue;
                }
                log_line("guest player %p plays its own character %s: party member %u's slot is made for it", guest.player,
                         own->character.name, body.member);
            } else if (!coming || guest.frames > 30 * 60) {
                if (coming) log_line("guest player %p: its character's face did not come in time", guest.player);
                give_member(party, guest);
            }
        } else if (guest.stage == kWaitingBody) {
            Body& body = g_bodies[guest.body];
            void* character = slot_character(guest.slot);
            void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
            bool ready = body.worn && field<uint32_t>(guest.slot, kSlotState) == 3 && driver &&
                         (field<uint8_t>(driver, kPlayerIsAi) || driver == guest.player);
            if (ready || guest.frames > 30 * 60) {
                if (!ready) log_line("guest player %p: its character was not made in time", guest.player);
                give_member(party, guest);
            }
        }
    }
}

// Switching members. Each player asks for a member with PartyManagerRequestPartyMemberSwitchMessage; the
// party manager queues {player, slot index} and the game's own switch carries the queue out: the player
// takes the member, the member's AI driver takes the player's old one, and nobody gets a member that
// another human drives. But it also makes the new member the leader (the one the companions follow) and
// tells every player that it is now selected, which moves every player's camera to it. So the DLL
// carries out the queue one request at a time before the game's update does: it refuses a member that
// another human drives, tells only the player who asked, and after a guest's switch gives the
// leadership back, so that the companions keep following the host.
static void switch_members(char* party, void* host) {
    Vector& queue = field<Vector>(party, kSwitchQueue);
    struct Request {
        void* player;
        uint64_t index;
    } requests[16];
    int count = (int)((queue.end - queue.begin) / sizeof(Request));
    if (count <= 0) return;
    if (count > 16) count = 16;
    memcpy(requests, queue.begin, count * sizeof(Request));
    queue.end = queue.begin;
    Vector& slots = field<Vector>(party, kSlots);
    uint32_t slot_count = (uint32_t)((slots.end - slots.begin) / kSlotSize);
    for (int i = 0; i < count; i++) {
        void* player = requests[i].player;
        uint32_t index = (uint32_t)requests[i].index;
        if (!is_player(player) || index >= slot_count) continue;
        char* slot = slots.begin + index * kSlotSize;
        uint32_t member = field<uint32_t>(slot, kSlotId);
        void* character = slot_character(slot);
        void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
        const char* who = player == host ? "the host" : "a guest";
        if (driver && driver != player && !field<uint8_t>(driver, kPlayerIsAi)) {
            log_line("%s asked for party member %u, which %s controls: refused", who, member,
                     driver == host ? "the host" : "a guest");
            continue;
        }
        Guest* guest = find_guest(player);
        if (guest && guest->stage != kDone) continue;  // not playing yet, or its member went back
        if (guest && member == kCassandraMember && only_cassandra(slots)) {
            log_line("a guest asked for Cassandra while she is the only companion: left to the story");
            continue;
        }
        if (guest && member == kInquisitorMember && !has_save_character(player)) {
            log_line("a guest asked for the Inquisitor: refused, its game did not get her appearance");
            continue;
        }
        void* before = field<void*>(player, kPlayerCharacter);
        void* leader = field<void*>(party, kLeader);
        memcpy(queue.begin, &requests[i], sizeof(Request));
        queue.end = queue.begin + sizeof(Request);
        // "Member selected" goes to the notified players: for this call, the one who asked.
        Vector& notified = field<Vector>(party, kNotified);
        Vector saved = notified;
        void* only[1] = {player};
        notified = {(char*)only, (char*)(only + 1), (char*)(only + 1)};
        Owners owners = save_owners(party);
        ((void (*)(void*))kRunSwitches)(party);
        restore_owners(party, owners);
        notified = saved;
        queue.end = queue.begin;
        if (!character || field<void*>(player, kPlayerCharacter) != character || before == character) {
            log_line("%s asked for party member %u: the game did not switch", who, member);
            continue;
        }
        if (guest) {
            field<void*>(party, kLeader) = leader;
            log_line("guest player %p switched from party member %u to %u", player, field<uint32_t>(guest->slot, kSlotId), member);
            guest->slot = slot;
        } else {
            log_line("%s switched to party member %u", who, member);
        }
    }
}

static void party_after(char* party) {
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        guest.frames++;
        if (guest.stage == kNoticing) {
            if (holds_pair(&field<Vector>(party, kSpawnNoticeQueue), (uint64_t)guest.player, (uint64_t)guest.slot)) continue;
            void* connection = connection_of(guest.player);
            if (connection) {
                send_selected(connection, false, field<uint32_t>(guest.slot, kSlotId));
                send_fade_in(connection, 1.0f);
            }
            log_line("guest player %p was told which member is its own%s", guest.player,
                     connection ? ", and to fade the game in" : ", but it has no connection");
            guest.stage = kDone;
            guest.playing_since = GetTickCount64();
        }
    }
}

// A component of characters writes, for each client, one bit: "this client drives the character".
// It finds the client of the character's driver without checking that there is one, which holds
// in single player, where only the host's client ever connects. Once a character went from a
// human (a guest, or the host after switching characters) to an AI player, the next client to
// connect makes the host crash there (null + 0x24A0). For a driver without a client, the guard sets
// for that one call the component's own "driven by the AI" flag, with which it writes 0 there.
GAME uintptr_t kDrivenByMethods = 0x141DED0B8;
GAME uintptr_t kDrivenByWrite = 0x1431E036B;  // entry 5: void(component, stream, connection written to)
const int kDrivenBySlot = 5;
typedef void (*DrivenByWriteFn)(void* component, void* stream, void* connection);
static DrivenByWriteFn g_driven_by_write = nullptr;
static int g_driven_by_guarded = 0;
static int g_driven_by_logged = 0;

static void driven_by_write_hook(void* component, void* stream, void* connection) {
    uint8_t& ai_driven = field<uint8_t>(component, -8);  // when set, the component writes 0 without looking
    if (!ai_driven) {
        void** reference = field<void**>(component, -0x190);
        void* entity = reference ? *reference : nullptr;
        void* driver = entity ? field<void*>(entity, kCharacterPlayer) : nullptr;
        if (!driver || !connection_of(driver)) {
            if (g_driven_by_guarded++ < 3) log_line("a character's driver %p has no client: written as not driven by this one", driver);
            ai_driven = 1;
            g_driven_by_write(component, stream, connection);
            ai_driven = 0;
            return;
        }
        if (g_trace && g_driven_by_logged < 40) {
            // Diagnostics: the bit "this client drives it", as the writer works it out, per connection.
            void* own = connection_of(driver);
            void* mark = own ? field<void*>(own, 0x24A0) : nullptr;
            g_driven_by_logged++;
            log_line("driven-by bit: character %p, driver %p (ai %d), written to %p; driver's connection %p, its +0x24A0 %p: bit %d",
                     entity, driver, (int)field<uint8_t>(driver, kPlayerIsAi), connection, own, mark, (int)(mark == connection));
        }
    }
    g_driven_by_write(component, stream, connection);
}
static PartyHandlerFn g_party_handler = nullptr;

void* connection_player(void* connection) { return field<void*>(connection, kConnectionPlayer); }

bool is_guest_player(void* player) {
    void* players = server_globals() ? field<void*>(server_globals(), 0x60) : nullptr;
    void* host = players ? ((void* (*)(void*))kFirstHuman)(players) : nullptr;
    return player && host && player != host && is_player(player) && !field<uint8_t>(player, kPlayerIsAi);
}

// A guest's player is about to be destroyed (its client disconnected). The party manager would then
// remove from the party the member whose owner is that player, so the member goes back first.
static int g_party_messages_logged = 0;

static uintptr_t party_handler_hook(void* self, void* message) {
    // Diagnostics: every message but ServerPlayerTickMessage (each player's, every second), with the
    // player (+0x28 for ServerPlayer messages), whether it is an AI, its character, and the spare AIs.
    if (g_trace && field<uint32_t>(message, 0xC) != 0x742F39AD && g_party_messages_logged < 2000) {
        g_party_messages_logged++;
        char* party = (char*)self - kPartyHandlerOffset;
        Vector& spares = field<Vector>(party, kSpareAis);
        void* player = field<void*>(message, 0x28);
        bool is_player_message = field<uint32_t>(message, 8) == 0xF3C93DD3 && player && is_player(player);
        log_line("server party message %08x/%08x: +28 %p%s character %p +40 %08x +44 %08x +48 %08x; %d spare AIs", field<uint32_t>(message, 8),
                 field<uint32_t>(message, 0xC), player, is_player_message ? (field<uint8_t>(player, kPlayerIsAi) ? " (AI)" : " (human)") : "",
                 is_player_message ? field<void*>(player, kPlayerCharacter) : nullptr, field<uint32_t>(message, 0x40),
                 field<uint32_t>(message, 0x44), field<uint32_t>(message, 0x48), (int)((spares.end - spares.begin) / 8));
    }
    // A switch request carries only the member. The game queues it for the human who controls the
    // leader, which in single player is the one player there is. The player who asked is the one of
    // the connection the message came from.
    if (field<uint32_t>(message, 8) == kPartyCategory && field<uint32_t>(message, 0xC) == kRequestSwitch) {
        Vector& queue = field<Vector>((char*)self - kPartyHandlerOffset, kSwitchQueue);
        ptrdiff_t before = queue.end - queue.begin;
        uintptr_t result = g_party_handler(self, message);
        if (queue.end - queue.begin > before) {
            void* connection = field<void*>(message, kMessageConnection);
            void* sender = connection ? field<void*>(connection, kConnectionPlayer) : nullptr;
            if (sender && is_player(sender))
                *(void**)(queue.end - 16) = sender;
            else
                queue.end -= 16;
        }
        return result;
    }
    if (field<uint32_t>(message, 8) == kServerPlayerCategory && field<uint32_t>(message, 0xC) == kServerPlayerDestroy) {
        void* player = field<void*>(message, 0x28);
        Guest* guest = player ? find_guest(player) : nullptr;
        if (guest) {
            if (guest->stage != kReturned) return_member((char*)self - kPartyHandlerOffset, *guest, "left the game");
            *guest = g_guests[--g_guest_count];
        }
    }
    return g_party_handler(self, message);
}

static void party_update_hook(void* self) {
    char* party = (char*)self - kPartyUpdateOffset;
    if (!g_host) {
        // A guest's own game, while it makes a character (a joined guest's server is not running).
        capture_my_build(party);
        g_party_update(self);
        return;
    }
    // A level is up (not the main menu), and not the one whose server is being stopped.
    if (member_creature(party, kInquisitorMember) && GetTickCount64() > g_server_stopped_at + 3000) {
        if (!g_party_up_since || g_party_up_since < g_server_stopped_at) g_party_up_since = GetTickCount64();
        g_party_alive_at = GetTickCount64();
    }
    watch_paperdoll_step("between party updates");
    dump_build(party);
    respawn_companions(party);
    watch_paperdoll_step("respawn_companions");
    respawn_host_character(party);
    watch_paperdoll_step("respawn_host_character");
    party_before(party);
    watch_paperdoll_step("party_before");
    void* players = field<void*>(server_globals(), 0x60);
    if (players) switch_members(party, ((void* (*)(void*))kFirstHuman)(players));
    watch_paperdoll_step("switch_members");
    char* leaving[kBodies] = {};
    bodies_before_update(party, leaving);
    watch_paperdoll_step("bodies_before_update");
    g_party_update(self);
    build_backpack();
    watch_paperdoll_step("the game's party update");
    bodies_after_update(party, leaving);
    keep_bodies(party);
    note_body_members();
    watch_paperdoll_step("bodies_after_update/keep_bodies");
    party_after(party);
    watch_paperdoll_step("party_after");
    place_guests();
    repair_companions(party);
    watch_paperdoll_step("place_guests/repair_companions");
    announce_bodies();
    paperdoll_screens_update();
    watch_paperdoll_step("announce_bodies/paperdoll_screens_update");
}

// Setup: the party's update, and on the host its messages and the characters' driver bit.
void install_party() {
    g_party_update = (PartyUpdateFn)kPartyUpdate;
    if ((uintptr_t)((void**)kPartyUpdateMethods)[kPartyUpdateSlot] != kPartyUpdate ||
        !replace_method(kPartyUpdateMethods, kPartyUpdateSlot, (void*)party_update_hook))
        log_line(g_host ? "cannot watch the party: guests will not get a companion" : "cannot watch the party: a new character gets no build");
    if (!g_host) return;
    g_driven_by_write = (DrivenByWriteFn)kDrivenByWrite;
    if ((uintptr_t)((void**)kDrivenByMethods)[kDrivenBySlot] != kDrivenByWrite ||
        !replace_method(kDrivenByMethods, kDrivenBySlot, (void*)driven_by_write_hook))
        log_line("cannot guard the characters' driver bit: a client joining after a switch can crash the host");
    g_party_handler = (PartyHandlerFn)kPartyHandler;
    if ((uintptr_t)((void**)kPartyHandlerMethods)[0] != kPartyHandler || !replace_method(kPartyHandlerMethods, 0, (void*)party_handler_hook))
        log_line("cannot watch the party's messages: a guest that leaves takes its companion with it");
}

// A connection the server still lists (a guest's may be gone).
bool live_connection(void* connection) {
    char* globals = *(char**)kServerGlobals;
    char* connections = globals ? field<char*>(globals, 0x68) : nullptr;
    if (!connections || !connection) return false;
    for (void** at = field<void**>(connections, 0x3AA0); at < field<void**>(connections, 0x3AA8); at++)
        if (*at == connection) return true;
    return false;
}

}  // namespace anchor
