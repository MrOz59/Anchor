// Faces: face records in the character-creation holder, and the guests' faces on their characters.

#pragma once

#include "core.h"
#include "bodies.h"
#include "characters.h"

namespace anchor {

void install_face(char* holder);
bool wear_face(char* character, const Blob& face, int head_id);
extern void* g_dressed[kBodies];
void check_redress();
void dress_portraits(void* party, Vector* members);

}  // namespace anchor
