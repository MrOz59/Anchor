// Armor made for the body that wears it.

#pragma once

#include "core.h"

namespace anchor {

const uintptr_t kRealmParty = 0x143388486;          // (realm): the realm's party interface; its method 1 = the holder
const int kItemRealm = 0x28, kCreatureBlueprint = 0x200, kHolderGender = 0x14, kHolderRace = 0x18;
void install_armor_looks();

}  // namespace anchor
