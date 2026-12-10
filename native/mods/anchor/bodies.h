// Host: guests' own characters as party members (bodies, builds, the party spawners), and
// experiments with them.

#pragma once

#include "core.h"
#include "characters.h"

namespace anchor {

// A guest's own character in the party. The guest takes a companion's slot; the slot's character is
// made again from the Inquisitor's blueprints for the guest's class, gender and race (see the spawner
// hook), with a build of its own in the party's member cache, under a key made from the character's
// ID, so that the companion's build stays the companion's. Each client draws it with the guest's face:
// its appearance component gets a head id of its own (see wear_face). When the guest leaves, the slot is
// made again as the companion, the guest character's build first kept under its key.
//
// The party makes a slot's character again when the slot's wanted look (+0xDC) differs from its current
// one (+0xD8) and the manager is marked for reconciliation (+0x1A8): it takes the character away (the
// member's build goes to the cache under the slot's member id, +0x10) and spawns a new one.
const int kSlotState = 0x00, kSlotWantedState = 0x04, kSlotWantedId = 0x14, kSlotLook = 0xD8, kSlotWantedLook = 0xDC;
const int kBodies = 4;  // slots, by fixed index

struct Body {
    bool wanted;       // the slot's character should be the guest's
    bool worn;         // it is
    bool leave;        // the guest left: make the companion again, at the next update
    bool leaving;      // that was asked
    bool hub;          // the slot was an empty one of a hub, made for the guest: when it leaves, it is emptied again
    uint32_t member;   // the companion whose slot it is
    uint32_t cache_id; // key of the guest character's build in the member cache
    int head_id;       // the face's head id on every client
    CustomCharacter character;
    GuestCharacter* own;  // its face
    char* build;          // its build (equipment, abilities, tactics, stats) as the member cache keeps one; null: none
    uint32_t build_size;
};

extern Body g_bodies[kBodies];
extern bool g_body_build_from_file;
void load_debug_build(Body& body);
bool copy_build(char* party, void* creature, Blob& out);
void* member_creature(char* party, uint32_t member);
uint32_t build_key(const CustomCharacter& character);
void ask_new_look(char* party, char* slot);
void bodies_before_update(char* party, char** leaving);
void bodies_after_update(char* party, char** leaving);
void repair_companions(char* party);
void keep_bodies(char* party);
void announce_bodies();
void respawn_companions(char* party);
void respawn_host_character(char* party);
void dump_build(char* party);
void install_bodies();
GAME uintptr_t kPartyManager = 0x14339BB64;    // the server's party manager
GAME uintptr_t kSlotByIndex = 0x14339C432;     // (manager, fixed index): its slot or null
GAME uintptr_t kPropertyValue = 0x142FF03A4;   // (property, type): pointer to the value
GAME uintptr_t kInt32Type = 0x142CEE758;

// As the handler does: an evaluation context from the entity's graph (+0x20), then the FixedIndex
// property of its data (+0x28) in that context.
GAME uintptr_t kPropertyContext = 0x14395BFD4;  // (graph, out 24-byte context)
void install_spawners();
// Hubs: the party has no companions there, and the level makes no one (see bodies.cpp).
bool party_in_hub(char* party);
char* hub_slot(char* party, int* index);  // an empty slot for a guest, and its fixed index
bool spawn_in_hub(char* slot, int index, uint32_t member);
void forget_hub_bodies();  // the level changes
int body_of_member(int member);

}  // namespace anchor
