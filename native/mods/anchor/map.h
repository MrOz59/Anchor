// The map's pins, dynamic pins and sub-area name on a guest's game, and announcing the journal and
// the map to the guest's HUD.

#pragma once

#include "core.h"
#include "side_channel.h"

namespace anchor {

extern Mirror g_pins_mirror;
extern Mirror g_dynamic_pins_mirror;
void install_map_name_trace();
void build_pins();
void apply_pins();
void build_dynamic_pins();
void apply_dynamic_pins();
void announce_journal_and_map();

}  // namespace anchor
