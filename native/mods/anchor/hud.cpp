// The party HUD's update (each client's per-frame hub), the portraits' ring, and the other
// players' movement.

#include "hud.h"
#include "backpack.h"
#include "creator.h"
#include "diag.h"
#include "faces.h"
#include "fog.h"
#include "guest_screens.h"
#include "join.h"
#include "journal.h"
#include "log.h"
#include "map.h"
#include "paperdoll.h"
#include "party.h"
#include "screens.h"
#include "ui.h"

namespace anchor {

// The party portraits. The base game draws a spiked ring around the portrait of the member the player
// controls, and a lighter one around the ally the player is choosing as a spell's target. The DLL puts
// that second ring on the portrait of the member another player controls, so that each player sees
// whom the other one plays. The ally-target ring is one portrait at a time, so with more than one guest
// it marks the first; while the player really is choosing an ally the game's own ring wins.
GAME uintptr_t kPartyHudMethods = 0x141E5DF50;  // the client's party HUD controller
const int kPartyHudUpdateSlot = 4;
GAME uintptr_t kPartyHudUpdate = 0x14340C99A;   // (controller, seconds)
GAME uintptr_t kPartyMembersSp = 0x14341F348;   // its vector of the members' weak references, in portrait order
GAME uintptr_t kPartyMembersMp = 0x1432889BF;   // the same in multiplayer (controller +0xF0 set)
GAME uintptr_t kUiSystem = 0x143A172E0;         // returns the UI system
const uint32_t kSelectedAsTarget = 0x29986B24;   // UI property: portrait index of the ally-target ring, -1 none
GAME uintptr_t kAllyTargetingType = 0x142D92BE0;  // UIAllyTargetingCompData: +0xDE set while choosing an ally
const int kChoosingAlly = 0xDE;
const int kCharacterDriver = 0x220;              // client character: the ClientPlayer that drives it
typedef void (*PartyHudUpdateFn)(void* self, float seconds);
static PartyHudUpdateFn g_party_hud_update = nullptr;
static int g_marked_portrait = -1;  // the ring the DLL last put, -1 none
static bool g_ring_cleared = false;  // a refresh cleared the ring last frame: put it back now
static bool g_was_choosing = false;
static ULONGLONG g_marked_at = 0;

void* local_client_player() {
    char* client = *(char**)kClientGlobals;
    char* players = client ? field<char*>(client, 0x60) : nullptr;
    return players ? field<void*>(players, 0x2A0) : nullptr;
}

// A client shows a character it does not drive itself from the server's samples of its position: the
// creature's observer (+0x4E8, picked while bit 2 of +0x190 is clear) puts its latest sample (+0x20)
// on the creature's physics character (observer +8) each frame, unless that physics character is in
// the mode in which it moves by itself (+0x380 nonzero). A character that a human drives is in that
// mode on every client, also where another human drives it, so there it stood still (or jumped on
// teleports) while its driver walked on. On each client, the physics characters of members driven by
// other humans are put back in the observed mode.
const int kCreatureFlags = 0x190;       // client creature: bit 2 = this client predicts (drives) it
const int kCreatureObserver = 0x4E8;    // client creature: the observer of the server's samples
const int kPhysicsSelfMoved = 0x380;    // physics character: nonzero = moves by itself, ignores the samples
static void* g_observed[8];
static int g_observed_count = 0;

static void observe_remote_members(Vector* members, void* local) {
    for (char* at = members->begin; at + 8 <= members->end; at += 8) {
        void** reference = *(void***)at;
        char* character = reference && *reference ? (char*)*reference - 8 : nullptr;
        if (!character) continue;
        void* driver = field<void*>(character, kCharacterDriver);
        if (!driver || driver == local || field<uint8_t>(driver, kPlayerIsAi) || (field<uint8_t>(character, kCreatureFlags) & 2)) continue;
        char* observer = field<char*>(character, kCreatureObserver);
        char* physics = observer ? field<char*>(observer, 8) : nullptr;
        if (!physics || !field<uint32_t>(physics, kPhysicsSelfMoved)) continue;
        field<uint32_t>(physics, kPhysicsSelfMoved) = 0;
        bool known = false;
        for (int i = 0; i < g_observed_count && !known; i++) known = g_observed[i] == character;
        if (!known) {
            if (g_observed_count < 8) g_observed[g_observed_count++] = character;
            else g_observed[0] = character;
            log_line("a character another player drives (%p) is shown from the server's samples now", character);
        }
    }
}

static void party_hud_update_hook(void* self, float seconds) {
    g_party_hud_update(self, seconds);
    report_traffic();
    if (!g_host) apply_backpack();
    if (!g_host) deliver_fog();
    if (!g_host) apply_journal();
    if (!g_host) sync_closed_entries(false);
    if (g_host) build_journal();
    if (!g_host) apply_pins();
    if (g_host) build_pins();
    if (!g_host) apply_dynamic_pins();
    if (g_host) build_dynamic_pins();
    if (!g_host) announce_journal_and_map();
    keep_new_character();
    void* ui = ((void* (*)())kUiSystem)();
    hold_pause_off((char*)ui);
    void* local = local_client_player();
    void* owner = ui && local ? ((void* (*)())kPartyHudOwner)() : nullptr;
    if (!owner) return;
    Vector* members = (Vector*)((void* (*)(void*))(field<uint8_t>(self, 0xF0) ? kPartyMembersMp : kPartyMembersSp))(owner);
    if (!members) return;
    check_ui_trace();
    check_journal_trace();
    check_redress();
    dress_portraits(owner, members);
    if (g_host) dress_paperdolls();
    observe_remote_members(members, local);
    if (!g_host) {
        reselect_paperdoll();
        check_view_override();
        keep_framing();
        answer_my_screen();
    }
    int driven = -1, portrait = 0;
    for (char* at = members->begin; at < members->end && at < members->begin + 4 * 8; at += 8) {
        void** reference = *(void***)at;
        char* character = reference && *reference ? (char*)*reference - 8 : nullptr;
        if (!character) continue;
        void* driver = field<void*>(character, kCharacterDriver);
        if (driven < 0 && driver && driver != local && !field<uint8_t>(driver, kPlayerIsAi)) driven = portrait;
        portrait++;
    }
    void** methods = *(void***)ui;
    void* targeting = ((void* (*)(void*, const void*, bool))methods[0x1A8 / 8])(ui, (const void*)kAllyTargetingType, true);
    bool choosing = targeting && field<uint8_t>(targeting, kChoosingAlly);
    bool ended = g_was_choosing && !choosing;
    g_was_choosing = choosing;
    if (choosing) return;
    ULONGLONG now = GetTickCount64();
    auto set_ring = [&](int portrait) {
        ((void (*)(void*, uint32_t, int, void*, int, bool))methods[0xD0 / 8])(ui, kSelectedAsTarget, portrait, nullptr, 2, true);
    };
    // A HUD made since the last mark starts without the ring, and the UI passes on only a value that
    // changed since the previous frame: clear it for one frame, then put it back.
    if (g_ring_cleared) {
        g_ring_cleared = false;
        set_ring(driven);
        g_marked_portrait = driven;
        g_marked_at = now;
        return;
    }
    if (g_portraits_refresh_at && now >= g_portraits_refresh_at) {
        g_portraits_refresh_at = --g_portraits_refreshes > 0 ? now + 3000 : 0;
        if (driven >= 0) {
            set_ring(-1);
            g_ring_cleared = true;
            return;
        }
    }
    // Put again after a choice of ally (the game clears the ring then) and every few seconds.
    if (driven == g_marked_portrait && !ended && (driven < 0 || now < g_marked_at + 2000)) return;
    set_ring(driven);
    if (driven != g_marked_portrait)
        log_line(driven >= 0 ? "party portrait %d is marked as driven by another player" : "no party portrait marked (%d)", driven);
    g_marked_portrait = driven;
    g_marked_at = now;
}

// Setup.
void install_party_hud() {
    g_party_hud_update = (PartyHudUpdateFn)kPartyHudUpdate;
    if ((uintptr_t)((void**)kPartyHudMethods)[kPartyHudUpdateSlot] != kPartyHudUpdate ||
        !replace_method(kPartyHudMethods, kPartyHudUpdateSlot, (void*)party_hud_update_hook))
        log_line("cannot mark the portraits of members other players drive");
}

}  // namespace anchor
