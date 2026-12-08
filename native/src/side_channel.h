// The DLLs' own channel: datagrams marked with kSideMagic on the game's UDP socket, taken out
// before the game reads them. Transfers in pieces, versioned snapshots (Mirror), and the
// dispatch of each kind of datagram.

#pragma once

#include "core.h"
#include "bounds.h"
#include "backpack.h"
#include "characters.h"

namespace anchor {

const char kSideMagic[8] = {'D', 'A', 'I', 'C', 'O', 'O', 'P', 1};  // the last byte is the version

enum SideKind : uint8_t {
    // The host's save character, for the guests' games to draw it.
    kAskCharacter = 1,  // guest -> host
    kCharacter = 2,     // host -> guest: CustomCharacter
    kAskFace = 3,       // guest -> host: u32 first piece wanted
    kFace = 4,          // host -> guest: pieces of the face
    // A guest's own character, made with the character creator in its game.
    kOfferCharacter = 5,  // guest -> host: guest ID, CustomCharacter, u32 face size
    kAskGuestFace = 6,    // host -> guest: u32 first piece wanted, or kNothingMissing once it has it all
    kGuestFace = 7,       // guest -> host: pieces of the face
    // Before a guest connects, from a socket of its own: which campaign the host plays.
    kHello = 8,    // guest -> host: guest ID
    kWelcome = 9,  // host -> guest: Welcome
    // Which party slots wear a guest's own character, and with which face.
    kWears = 10,   // host -> guest: Wears
    // A guest's own character's build (equipment, abilities, stats), after its face.
    kAskGuestBuild = 11,  // host -> guest: u32 first piece wanted
    kGuestBuild = 12,     // guest -> host: pieces of the build
    // Whether a guest's HUD shows (it has no full screen open, so no Character Record or Inventory).
    kScreenState = 13,    // guest -> host: u8 1 = the HUD shows
    // The party's backpack, as the host's server keeps it (see build_backpack).
    kAskBackpack = 14,  // guest -> host: u32 version it has, u32 version it is receiving, u32 first piece it misses
    kBackpack = 15,     // host -> guest: u32 version, u32 total size, u32 offset, u32 length, then the bytes
    // A map's fog of war, as the host's server keeps it (fog.cpp).
    kAskFog = 16,  // guest -> host: u32 map id, u32 request, u32 first piece it misses
    kFog = 17,     // host -> guest: u32 map id, u32 request, u32 flag, u32 total size, u32 offset, u32 length, bytes
    // The journal entries' states (journal.cpp), as a Mirror.
    kAskJournal = 18,  // guest -> host: as kAskBackpack
    kJournal = 19,     // host -> guest: as kBackpack
    // The map pins' states on the client (map.cpp), as a Mirror.
    kAskPins = 20,  // guest -> host: as kAskBackpack
    kPins = 21,     // host -> guest: as kBackpack
    // The map's dynamic pins (quest objectives and the like; map.cpp), as a Mirror.
    kAskDynamicPins = 22,  // guest -> host: as kAskBackpack
    kDynamicPins = 23,     // host -> guest: as kBackpack
};

uint32_t first_missing(const Blob& blob);

void send_ask(SOCKET udp, const sockaddr_in& to, SideKind kind, uint32_t first);
void ask_pieces(SOCKET udp, const sockaddr_in& to, SideKind kind, Blob& blob);

// Whether each guest's HUD shows, by the guest's address (host; written with g_lock held).
struct PeerHud {
    sockaddr_in peer;
    bool visible;
    ULONGLONG at;
};

extern PeerHud g_peer_huds[8];
extern int g_peer_hud_count;

// A snapshot that the host's DLL keeps and a guest's DLL copies: versioned and sent in pieces, as the
// backpack is (the guest asks with `ask`, the host answers with `answer`).
struct Mirror {
    SideKind ask, answer;
    Backpack sending;    // host: the latest snapshot
    Backpack receiving;  // guest: the one coming
    Backpack pending;    // guest: a complete one not put into the game yet
    uint32_t have;       // guest: the newest version received whole
    ULONGLONG asked;
    ULONGLONG traced;    // guest, with ANCHOR_TRACE: when its progress was last told
};

bool mirror_offer(Mirror& mirror, char* data, uint32_t size);
void mirror_ask(SOCKET udp, const sockaddr_in& host, Mirror& mirror);
bool side_datagram(SOCKET udp, const char* packet, int size, const sockaddr_in& from);
void send_screen_state(SOCKET udp, const sockaddr_in& host);
void ask_character(SOCKET udp, const sockaddr_in& host);
void ask_face(SOCKET udp, const sockaddr_in& host);

}  // namespace anchor
