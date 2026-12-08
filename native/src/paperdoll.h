// Host: the paperdoll scene of guests' characters (body, face), and diagnostics of the paperdoll
// entities.

#pragma once

#include "core.h"
#include "bodies.h"

namespace anchor {

void install_paperdoll_bodies();
void watch_paperdoll_step(const char* step);
void install_paperdoll_trace();
extern volatile int g_body_members[kBodies];
void note_client_paperdoll(char* manager);
void note_body_members();
int paperdoll_body(char* creature);
void dress_paperdolls();

}  // namespace anchor
