// Co-op rules on the server: conversations belong to the host, no pause, no leash for guests,
// level events fire once.

#pragma once

#include "core.h"

namespace anchor {

void install_conversations();
bool guests_playing();
void install_no_pause();
void place_guests();
void install_no_leash();
void install_event_syncs();

}  // namespace anchor
