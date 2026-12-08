// The Character Record and Inventory screens with more than one player: requests and answers
// between the players' games.

#pragma once

#include "core.h"

namespace anchor {

const uintptr_t kPaperdollListeners[] = {0x14336C625, 0x14347A544, 0x1434D0E83, 0x1434D0CD7};
const uint32_t kPaperdollCategory = 0x38E42778, kPaperdollInternal = 0x2BA593DF;
const uint32_t kPaperdollReady = 0x09B03F9E, kPaperdollChanged = 0x4F01F0EF;
extern PaperdollListenerFn g_paperdoll_listeners[4];
void paperdoll_screens_update();
void reselect_paperdoll();
void install_paperdoll_screens();
void install_brain_trace();
void install_blueprint_guard();

}  // namespace anchor
