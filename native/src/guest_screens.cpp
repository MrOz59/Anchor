// Guest: its own Character Record and Inventory, framed on its character in the world.

#include "guest_screens.h"
#include "bodies.h"
#include "characters.h"
#include "faces.h"
#include "hud.h"
#include "join.h"
#include "log.h"
#include "screens.h"
#include "ui.h"

namespace anchor {

// Guest: its own Character Record and Inventory. A client paperdoll manager (one per screen type)
// asks the server for the screen (method 0x143516AC0 in each manager class's table: sends
// PaperdollSpawnPaperdollMessage, then starts the screen's camera) and waits for the server's
// ReadyToDisplay. The host's server makes paperdolls for one player only (two players' screens held it
// up or crashed it), so it leaves a guest's requests alone, and the guest's DLL answers its own game:
// a ReadyToDisplay with one row, the guest's own character, shown as its world creature. Every change
// made there (behaviors, abilities, equipment) goes to the server as usual, about that creature.
typedef uintptr_t (*RequestScreenFn)(void* manager);
const uintptr_t kRequestScreen = 0x143516AC0;
const uintptr_t kRequestScreenEntries[] = {0x141E83D88, 0x141E83F38, 0x141E8FB78, 0x141E8FCE8, 0x141E90068, 0x141E90698, 0x141E90808};
static RequestScreenFn g_request_screen = nullptr;
static char* g_screen_asked = nullptr;  // the manager whose screen waits for its answer
static ULONGLONG g_screen_answer_at = 0;
static int g_screen_rows[2];  // {count, member id}: the answer's member list (count at -4)

// The guest's game does not even ask: the request (and what the original does on the client with it)
// held up the host's own screen whenever it opened while a guest's screen was open.
static uintptr_t request_screen_hook(void* manager) {
    if (g_host || g_paperdoll_native) return g_request_screen(manager);
    g_screen_asked = (char*)manager;
    g_screen_answer_at = GetTickCount64() + 300;
    return 0;
}

// The guest's own character's world creature on this client, and its party member id.
char* my_world_creature(int* member) {
    if (!g_have_mine) return nullptr;
    EnterCriticalSection(&g_lock);
    Wears wears = g_worn;
    LeaveCriticalSection(&g_lock);
    char* creature = nullptr;
    for (uint32_t k = 0; k < wears.count && !creature; k++)
        if (memcmp(wears.faces[k].character, g_mine.more + 1, sizeof wears.faces[k].character) == 0 && wears.faces[k].index >= 0 &&
            wears.faces[k].index < kBodies)
            creature = (char*)g_dressed[wears.faces[k].index];
    if (!creature) return nullptr;
    // The client party's members by id: a tree at +0x190 (root +0x1A0, low bit a flag; node: right +0,
    // left +8, key +0x18, creature +0x20).
    char* party = (char*)((void* (*)())kPartyHudOwner)();
    char* stack[64];
    int depth = 0;
    char* node = party ? (char*)(field<uintptr_t>(party, 0x1A0) & ~(uintptr_t)1) : nullptr;
    *member = -1;
    while ((node || depth) && *member < 0) {
        if (node) {
            if (depth < 64) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        if (field<char*>(node, 0x20) == creature) *member = field<int>(node, 0x18);
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    return *member >= 0 ? creature : nullptr;
}

// The guest's screens show its own character from the front, where it stands: no paperdoll scene is
// made for it (that is the server's), so the main view looks at its world creature while a screen is
// open. The client camera manager (0x1429CB0C8) keeps one view per player (+8 list, +0x10 count); the
// active camera writes the view's render transform (+0xEF0, the previous one +0xF30: rows right, up,
// back, position) each frame, and the frame's view setup (0x1439A95D7) copies it out right after it
// waits for the last render job (method 6 of table 0x141F6C140): the transform is put there in between.
// The "held camera" the game's own request sets (view +0x10, +0x54) only feeds a second view.
typedef void (*WaitRenderJobFn)(void* self);
const uintptr_t kRenderJobMethods = 0x141F6C140, kWaitRenderJob = 0x1439D859E;
const uintptr_t kCameraManager = 0x1429CB0C8;
const int kViewTransform = 0xEF0, kViewPreviousTransform = 0xF30;
const int kCreatureTransform = 0x7B0;  // client creature: rows right, up, forward, position
const float kFrameDistance = 2.4f, kFrameHeight = 1.0f, kFrameSide = -1.1f;
static WaitRenderJobFn g_wait_render_job = nullptr;
static char* volatile g_framed = nullptr;  // the guest's world creature while one of its screens is open
static volatile bool g_framed_hidden = false;
static ULONGLONG g_framed_since = 0;

// Diagnostics (ANCHOR_TRACE): a file anchor-view next to the DLL holding "x y z bx by bz" puts the
// camera of the guest's screens at x y z, looking against the (horizontal) back vector, instead of in
// front of its character. Read every second; without the file the normal framing is back.
static float g_view_override[6];
static volatile bool g_view_override_on = false;
static ULONGLONG g_view_checked = 0;

void check_view_override() {
    ULONGLONG now = GetTickCount64();
    if (!g_trace || now < g_view_checked + 1000) return;
    g_view_checked = now;
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-view", path);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    char text[160] = "";
    DWORD got = 0;
    if (file != INVALID_HANDLE_VALUE) {
        ReadFile(file, text, sizeof text - 1, &got, nullptr);
        CloseHandle(file);
    }
    text[got] = 0;
    float v[6];
    bool on = sscanf(text, "%f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6;
    if (on) memcpy(g_view_override, v, sizeof v);
    if (on != g_view_override_on)
        log_line(on ? "diagnostics: the screens' camera stands at %.2f %.2f %.2f" : "diagnostics: the screens' camera frames your character again",
                 v[0], v[1], v[2]);
    g_view_override_on = on;
}

static void wait_render_job_hook(void* self) {
    g_wait_render_job(self);
    char* creature = g_framed;
    char* manager = creature ? *(char**)kCameraManager : nullptr;
    char** views = manager && field<uint32_t>(manager, 0x10) ? field<char**>(manager, 8) : nullptr;
    char* view = views ? views[0] : nullptr;
    if (!view) return;
    if (g_view_override_on) {
        const float* v = g_view_override;
        float length = sqrtf(v[3] * v[3] + v[5] * v[5]);
        if (!(length > 0.1f)) return;
        float bx = v[3] / length, bz = v[5] / length;
        float* to = &field<float>(view, kViewTransform);
        alignas(16) float frame[16] = {bz, 0, -bx, 0, 0, 1, 0, 0, bx, 0, bz, 0, v[0], v[1], v[2], to[15]};
        memcpy(to, frame, sizeof frame);
        memcpy(&field<float>(view, kViewPreviousTransform), frame, sizeof frame);
        return;
    }
    const float* at = &field<float>(creature, kCreatureTransform);
    float fx = at[8], fz = at[10], length = sqrtf(fx * fx + fz * fz);
    if (!(length > 0.1f)) return;
    fx /= length;
    fz /= length;
    float* to = &field<float>(view, kViewTransform);
    float right[3] = {fz, 0, -fx};
    alignas(16) float frame[16] = {right[0], 0, right[2], 0, 0, 1, 0, 0, fx, 0, fz, 0,
                                   at[12] + fx * kFrameDistance + right[0] * kFrameSide, at[13] + kFrameHeight,
                                   at[14] + fz * kFrameDistance + right[2] * kFrameSide, to[15]};
    memcpy(to, frame, sizeof frame);
    memcpy(&field<float>(view, kViewPreviousTransform), frame, sizeof frame);
}

// Behind the host's screens is the paperdoll scene's dark stage, which the skill trees and item lists
// are drawn for; behind the guest's is its world, where the icons were hard to make out. While one of
// the guest's screens is open, the world is dimmed with the fade manager's screen channel (+0x34: 0
// clear .. 1 black; the UI is drawn over it, and the game does not reset it), nearly black behind the
// Character Record, like the host's, and less behind the Inventory, which shows the character. The
// channel's earlier value is put back when the screen closes, unless the game changed it meanwhile.
const int kFadeScreenValue = 0x34;
const int kInventoryScreen = 1, kRecordScreen = 4;  // the client paperdoll managers' screen types
const float kRecordDim = 0.85f, kInventoryDim = 0.5f;
static int g_framed_type = 0;
static float g_dim_before = 0, g_dim_set = -1;

static void dim_world() {
    char* fade = *(char**)kFadeManager;
    if (!fade) return;
    float& screen = field<float>(fade, kFadeScreenValue);
    if (g_framed) {
        float want = g_framed_type == kRecordScreen ? kRecordDim : kInventoryDim;
        if (g_dim_set < 0) {
            g_dim_before = screen;
            log_line("paperdoll: the world behind your screen is dimmed (%.2f)", want);
        }
        screen = want;
        g_dim_set = want;
        return;
    }
    if (g_dim_set < 0) return;
    if (screen == g_dim_set) screen = g_dim_before;
    g_dim_set = -1;
}

// From the party HUD's update: the framing lasts until the HUD is back (the screen closed).
void keep_framing() {
    if (g_framed) {
        if (!g_hud_visible) g_framed_hidden = true;
        bool closed = g_hud_visible && (g_framed_hidden || GetTickCount64() > g_framed_since + 3000);
        int member = -1;
        char* creature = closed ? nullptr : my_world_creature(&member);
        if (!creature)
            log_line(closed ? "paperdoll: your screen closed, the camera is yours again" : "paperdoll: your character is gone, the camera is yours again");
        g_framed = creature;
    }
    dim_world();
}

// Guest, from the party HUD's update (the client's thread).
void answer_my_screen() {
    if (!g_screen_asked || GetTickCount64() < g_screen_answer_at) return;
    char* manager = g_screen_asked;
    g_screen_asked = nullptr;
    if (g_screen_answer_off) {
        log_line("paperdoll: your screen gets no answer (ANCHOR_SCREEN_ANSWER=0)");
        return;
    }
    int member = -1;
    char* creature = my_world_creature(&member);
    if (!creature) {
        log_line("paperdoll: your character is not here: the screen cannot show it");
        return;
    }
    g_screen_rows[0] = 1;
    g_screen_rows[1] = member;
    alignas(16) uint8_t message[0x80] = {};
    field<uint32_t>(message, 8) = kPaperdollInternal;
    field<uint32_t>(message, 0xC) = kPaperdollReady;
    field<int32_t>(message, 0x40) = ((int (*)(void*))(*(void***)manager)[0xC8 / 8])(manager);
    field<int*>(message, 0x48) = &g_screen_rows[1];
    field<int32_t>(message, 0x50) = 0;
    field<void*>(message, 0x58) = nullptr;           // ghost reference: no handle,
    field<char*>(message, 0x60) = creature + 0x80;   // the entity (+0x80)
    log_line("paperdoll: your screen (type %d) shows your own character (member %d, %p)", field<int32_t>(message, 0x40), member, creature);
    g_framed_type = field<int32_t>(message, 0x40);
    g_paperdoll_listeners[2] = (PaperdollListenerFn)kPaperdollListeners[2];
    g_paperdoll_listeners[2](manager + 0xC8, message);
    if (g_wait_render_job) {
        if (!g_framed) log_line("paperdoll: the camera looks at your character from the front");
        g_framed_hidden = false;
        g_framed_since = GetTickCount64();
        g_framed = creature;
    }
}

// Setup, on a guest: its own Character Record and Inventory.
void install_guest_screens() {
    g_request_screen = (RequestScreenFn)kRequestScreen;
    for (uintptr_t entry : kRequestScreenEntries)
        if (*(uintptr_t*)entry != kRequestScreen || !replace_method(entry, 0, (void*)request_screen_hook))
            log_line("cannot watch the screens' requests (%llx): your Character Record or Inventory may wait forever",
                     (unsigned long long)entry);
    g_wait_render_job = (WaitRenderJobFn)kWaitRenderJob;  // before the hook can run
    if (((uintptr_t*)kRenderJobMethods)[6] != kWaitRenderJob || !replace_method(kRenderJobMethods, 6, (void*)wait_render_job_hook)) {
        g_wait_render_job = nullptr;
        log_line("cannot reach the camera: your Character Record and Inventory show the world behind them");
    }
}

}  // namespace anchor
