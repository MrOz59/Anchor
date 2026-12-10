// Diagnostics: sub-levels, how the server is made (ANCHOR_SPAWN_FLAGS), and the network messages
// each game sends (ANCHOR_TRAFFIC=1).

#pragma once

#include "core.h"

namespace anchor {

void install_sublevel_trace();
void install_server_trace();
void report_traffic();
void install_traffic();

}  // namespace anchor
