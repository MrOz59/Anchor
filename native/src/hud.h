// The party HUD's update (each client's per-frame hub), the portraits' ring, and the other
// players' movement.

#pragma once

#include "core.h"

namespace anchor {

const uintptr_t kPartyHudOwner = 0x14341EA06;    // the party object the member lists hang off
void* local_client_player();
void install_party_hud();

}  // namespace anchor
