// The Character Record and Inventory header, and "Equipped by", for a guest's character.

#pragma once

#include "core.h"

namespace anchor {

char* client_party_member(void* party, int member);
bool is_creature(char* entity);
void install_record_header();

}  // namespace anchor
