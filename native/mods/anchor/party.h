// Host: each guest gets a party member to control; switching members; the party's update.

#pragma once

#include "core.h"

namespace anchor {

GAME uintptr_t kFirstHuman = 0x143BA4171;     // player*(players): the first player that is not an AI (the host)

// Party manager fields.
const int kSlots = 0x220;           // vector of member slots, 0xE0 bytes each
const int kSlotSize = 0xE0;
const int kSlotId = 0x10;
const int kSlotIndex = 0x28;
const int kPlayerIsAi = 0x13A8;
const int kPlayerCharacter = 0x1488;
const int kCharacterPlayer = 0x268;
const int kConnectionPeer = 0x618;    // in a server connection: the client's address (sockaddr)

// The party manager's own way to give a member to a human player (multiplayer): it takes the
// character from its AI player (put aside, to be deleted), gives it to the player, puts the player
// in the character's team, adds it to the players told about the party, queues the "member spawned"
// notices for it (last argument), and makes the member leader only if there is none.
GAME uintptr_t kAssignMember = 0x1433AAAC2;  // bool(party, player, slot, notify)
void* slot_character(void* slot);
void* connection_of(void* player);
void send_selected(void* connection, bool local, uint32_t member);
enum GuestStage { kSwitching, kNoticing, kDone, kGaveUp, kReturned, kWaitingFace, kWaitingBody };

struct Guest {
    void* player;
    void* slot;  // the member it controls now
    void* ai;    // an AI player without a character, kept to take the guest's member when it leaves
    void* owned;            // the slot whose owner was made the guest, for the "member spawned" notices
    uint64_t owned_before;  // that slot's owner before
    GuestStage stage;
    int frames;  // in the current stage
    int body;    // fixed index of the slot that wears its own character, -1 none
    ULONGLONG playing_since;  // when it got its member (stage kDone)
    bool placed;              // its own character was put next to the host's
    bool dropped;             // its connection was closed by the host (it stopped answering)
    bool temporary_slot;                 // its body was made in an empty slot (see spawn_in_empty_slot)
};

void list_member(char* party, char* slot, bool in);  // a temporary guest slot in or out of the makeup clients get
extern Guest g_guests[8];
extern int g_guest_count;
Guest* find_guest(void* player);

// The save's own character, the Inquisitor, is put together on each client from what the character
// creator chose, which comes with the save. A guest's game gets it from the host (see the side
// channel); one that did not, shows her with only her weapons and turns its camera upside down when
// it drives her, so such a guest gets only companions.
const uint32_t kInquisitorMember = 0;
void* connection_player(void* connection);
bool is_guest_player(void* player);
void install_party();
bool live_connection(void* connection);

}  // namespace anchor
