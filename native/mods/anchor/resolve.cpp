// Anchor's addresses on any build: its signature table, and the game's measures it keeps.

#include "resolve.h"

#include "core.h"
#include "log.h"

namespace anchor {

uintptr_t g_image_end = kImageBase + shared::kReferenceSize;
uintptr_t g_code_start = kImageBase, g_code_end = kImageBase;

static const shared::Signature kSignatures[] = {
#include "signatures.inc"
};

static void keep(const shared::GameImage& image) {
    g_image_end = image.end;
    g_code_start = image.code_start;
    g_code_end = image.code_end;
}

bool measure_game(bool* reference) {
    shared::GameImage image;
    if (!shared::measure_game(&image)) return false;
    keep(image);
    *reference = image.reference;
    return true;
}

bool resolve_game_addresses(bool reference) {
    return shared::resolve_game_addresses(g_self, kSignatures, sizeof kSignatures / sizeof kSignatures[0], reference,
                                          log_line);
}

}  // namespace anchor
