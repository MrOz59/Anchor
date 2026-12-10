// The party's backpack on a guest's game: the host's snapshot of the server inventory, its
// transfer, and the guest's copy.

#pragma once

#include "core.h"

namespace anchor {

// The party's backpack on a guest's game. The host's DLL keeps a snapshot of the backpack (see
// build_backpack: u32 item count, then for each item u32 id, u32 size and the bytes that make the item
// on a client), with a version that changes whenever the backpack does. A guest asks for versions it
// does not have and the host sends the snapshot in pieces, as for the faces; the guest's DLL then puts
// the differences into its own game's backpack (see apply_backpack).
const uint32_t kBackpackChunk = 1200;
const uint32_t kBackpackMax = 1 << 20;
const uint32_t kBackpackPieces = (kBackpackMax + kBackpackChunk - 1) / kBackpackChunk;

struct Backpack {
    char* data;
    uint32_t size;
    uint32_t version;  // 0: none
    bool ready;        // host: built; guest: complete
    uint8_t pieces[kBackpackPieces];  // guest: which pieces came
};

extern Backpack g_backpack;
uint32_t backpack_first_missing(const Backpack& backpack);
void send_backpack(SOCKET udp, const sockaddr_in& to, uint32_t first);
void receive_backpack(const char* data, int size);
void ask_backpack(SOCKET udp, const sockaddr_in& host);
void build_backpack();
void apply_backpack();
void watch_inventories(bool host);

}  // namespace anchor
