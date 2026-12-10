// Guest: its own Character Record and Inventory, framed on its character in the world.

#pragma once

#include "core.h"

namespace anchor {

char* my_world_creature(int* member);
void check_view_override();
void keep_framing();
void answer_my_screen();
void install_guest_screens();

}  // namespace anchor
