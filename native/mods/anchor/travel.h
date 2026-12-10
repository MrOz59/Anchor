// Region changes: the host's server stops, and a guest follows the host to its next level.

#pragma once

#include "core.h"

namespace anchor {

extern bool g_follow_host;
extern bool g_follow_in_level;
extern bool g_following;
extern ULONGLONG g_follow_since;
const ULONGLONG kFollowWait = 90000;
bool install_follow_host();
void install_server_stop_watch();

}  // namespace anchor
