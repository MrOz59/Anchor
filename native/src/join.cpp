// A guest joining: from the main menu to the host's campaign, the hello, and undoing the level's
// blocks (audio, input) when its game starts.

#include "join.h"
#include "secure.h"
#include "characters.h"
#include "log.h"
#include "net.h"
#include "side_channel.h"
#include "travel.h"

namespace anchor {

const uintptr_t kFadeIn = 0x1439EE997;
const int kFadeAudioValue = 0x124;  // current value of channel 7 (1 = faded out)
const int kFadeInputValue = 0x19C;  // channel 10
const int kUiStatePlaying = 5;
// (fade manager, name, screen channel 0-3 or 4 = none, UI 0-1 or 2, audio 0-1 or 2, movie, rumble, input,
//  seconds, ?, callback, ?)
typedef void (*FadeInFn)(void* fade, const char* name, int screen, int ui, int audio, bool movie, bool rumble, bool input,
                         float seconds, float unknown, void* callback, void* other);
static ULONGLONG g_unblock_from = 0;  // guest: when its UI started playing; 0 = nothing to watch
static ULONGLONG g_unblock_last = 0;
static int g_unblock_tries = 0;
ULONGLONG g_ui_start_at = 0;  // guest: when to start its UI graphs (see start_guest_ui); 0 = nothing to do
ULONGLONG g_portraits_refresh_at = 0;  // when to put the portrait ring again for a HUD made since (0: no need)
int g_portraits_refreshes = 0;         // how many more times; the HUD's movie comes some seconds after its screen

// Called often on the guest (from the socket hook).
void unblock_guest() {
    ULONGLONG from = g_unblock_from;
    if (!from) return;
    ULONGLONG now = GetTickCount64();
    if (now < from + 2000 || now < g_unblock_last + 4000) return;
    char* fade = *(char**)kFadeManager;
    if (!fade) return;
    float audio = *(float*)(fade + kFadeAudioValue), input = *(float*)(fade + kFadeInputValue);
    if (audio < 0.99f && input < 0.99f) {
        g_unblock_from = 0;
        if (g_unblock_tries) log_line("input and audio are faded in");
        return;
    }
    if (now > from + 60000 || g_unblock_tries >= 5) {
        g_unblock_from = 0;
        log_line("gave up fading in the input (%.2f) and the audio (%.2f)", input, audio);
        return;
    }
    g_unblock_last = now;
    g_unblock_tries++;
    log_line("the level still blocks the input (%.2f) and mutes the audio (%.2f): fading them in", input, audio);
    ((FadeInFn)kFadeIn)(fade, "DAI co-op - guest fade in", 4, 2, audio >= 0.99f ? 1 : 2, false, false, input >= 0.99f, 1.0f,
                        0.0f, nullptr, nullptr);
}

// Diagnostics (ANCHOR_TRACE): the UI system is told of each change of UI state (2/3 loading single
// or multiplayer, 5 playing, 7 title screen and menus) through this method; log the new state and who changed it.
const uintptr_t kUiStateListenerMethods = 0x141EA8170;
const uintptr_t kUiStateChanged = 0x143461C6C;  // entry 5: (UI system + 0x30, ?, state record with the state at +8)
typedef uintptr_t (*UiStateChangedFn)(void* self, void* a2, void* state, void* a4);
static UiStateChangedFn g_ui_state_changed = nullptr;
const uintptr_t kConnectMessage = 0x1431194CC;  // makes the client's "connect to server" message (0x90 bytes); +0x28 address
const uintptr_t kPostDeferred = 0x14304DC25;    // void(dispatcher, heap message, delay): takes the message
char g_join_address[64] = "";
bool g_join_posted = false;

// A message for the UI system that it would also get on its own when the game starts: posted with a
// delay, it makes the UI's message handler run then, on the UI's own thread (see start_guest_ui).
const uintptr_t kUiNotificationsMessage = 0x144B1F7BC;  // makes a UITrySendingAllNotificationsMessage (0x40 bytes)

void post_ui_tick(float delay) {
    char* globals = *(char**)kClientGlobals;
    void* message = globals ? ((void* (*)(size_t, void*))kAllocate)(0x50, (void*)kMessageArena) : nullptr;
    if (!message) return;
    ((void* (*)(void*))kUiNotificationsMessage)(message);
    ((void (*)(void*, void*, float))kPostDeferred)(globals + 8, message, delay);
}

static void post_connect(const char* address, float delay) {
    char* globals = *(char**)kClientGlobals;
    void* message = globals ? ((void* (*)(size_t, void*))kAllocate)(0x90, (void*)kMessageArena) : nullptr;
    if (!message) return;
    ((void* (*)(void*))kConnectMessage)(message);
    ((void (*)(void*, const char*, unsigned))kStringAssign)((char*)message + 0x28, address, (unsigned)strlen(address));
    ((void (*)(void*, void*, float))kPostDeferred)(globals + 8, message, delay);
}

// What the pause menu's "Main Menu" posts: ClientExitToMenuMessage, +0x28 the reason (0 none).
const uintptr_t kExitToMenuMessage = 0x144BD81D9;  // makes one (0x30 bytes)
const int kUiStateFrontend = 7;
bool g_connect_at_menu = false;  // guest: connect to the host once back in the main menu

void post_exit_to_menu() {
    char* globals = *(char**)kClientGlobals;
    void* message = globals ? ((void* (*)(size_t, void*))kAllocate)(0x30, (void*)kMessageArena) : nullptr;
    if (!message) return;
    ((void* (*)(void*))kExitToMenuMessage)(message);
    field<int>(message, 0x28) = 0;
    ((void (*)(void*, void*, float))kPostDeferred)(globals + 8, message, 0.0f);
}
HelloState g_hello = kNoHello;
ULONGLONG g_hello_next = 0;
static int g_hello_tries = 0;
static bool g_need_character = false;  // guest: the host's campaign has no character of this guest's
bool g_open_creator = false;    // guest: start a new game's character creator (see open_creator)

void start_asking_host(float delay) {
    g_hello = kAskingHost;
    g_hello_tries = 0;
    g_hello_next = GetTickCount64() + (ULONGLONG)(delay * 1000) - 250;
    post_ui_tick(delay);
}

bool parse_address(const char* text, sockaddr_in& address) {
    char ip[64];
    const char* colon = strchr(text, ':');
    size_t length = colon ? (size_t)(colon - text) : strlen(text);
    if (length >= sizeof ip) return false;
    memcpy(ip, text, length);
    ip[length] = 0;
    address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = inet_addr(ip);
    address.sin_port = htons((u_short)(colon ? atoi(colon + 1) : kDefaultPort));
    return address.sin_addr.s_addr != INADDR_NONE;
}

// Guest: whether a datagram comes from the host it joins. Always true when the host's address is not
// known (the old mode, with -Client.ServerIp).
bool from_host(const sockaddr_in& from) {
    sockaddr_in host;
    if (!g_join_address[0] || !parse_address(g_join_address, host)) return true;
    return from.sin_addr.s_addr == host.sin_addr.s_addr && from.sin_port == host.sin_port;
}

void ask_host() {
    ULONGLONG now = GetTickCount64();
    if (g_hello != kAskingHost || now < g_hello_next) return;
    if (g_follow_in_level && now > g_follow_since + kFollowWait) {
        g_follow_in_level = false;
        g_following = false;
        g_follow_host = true;
        g_hello = kNoHello;
        log_line("the host's next level did not come in time: back to the main menu, to wait there");
        post_exit_to_menu();
        return;
    }
    // The UI's tick comes back a little after the second: next time is due by then.
    g_hello_next = now + 900;
    post_ui_tick(1.0f);
    load_guest_id();
    sockaddr_in host;
    if (!g_have_guest_id || !parse_address(g_join_address, host)) {
        log_line("cannot ask the host: %s", g_have_guest_id ? "bad address" : "no guest ID");
        g_hello = kNoHello;
        return;
    }
    if (!g_winsock) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
        g_winsock = true;
    }
    SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp == INVALID_SOCKET) return;
    char hello[9 + 16];
    memcpy(hello, kSideMagic, 8);
    hello[8] = kHello;
    memcpy(hello + 9, g_guest_id, 16);
    send_sealed(udp, hello, sizeof hello, host);
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(udp, &readable);
    timeval wait = {0, 300000};
    char reply[256];
    sockaddr_in from = {};
    int got = select(0, &readable, nullptr, nullptr, &wait) == 1 ? receive_opened(udp, reply, sizeof reply, from) : kNothingToRead;
    closesocket(udp);
    Welcome welcome;
    if (got < 9 + (int)sizeof welcome || from.sin_addr.s_addr != host.sin_addr.s_addr || from.sin_port != host.sin_port ||
        memcmp(reply, kSideMagic, 8) != 0 || reply[8] != kWelcome) {
        if (g_hello_tries++ % 10 == 0) log_line("the host %s does not answer yet", g_join_address);
        return;
    }
    memcpy(&welcome, reply + 9, sizeof welcome);
    welcome.name[sizeof welcome.name - 1] = 0;
    if (!welcome.playing) {
        if (g_hello_tries++ % 10 == 0) log_line("the host has no campaign loaded yet: waiting");
        return;
    }
    g_hello = kHostAnswered;
    memcpy(g_campaign, welcome.campaign, sizeof g_campaign);
    g_have_campaign = true;
    char campaign[33];
    hex_words(g_campaign, campaign);
    log_line("the host plays campaign %s%s%s", campaign, welcome.known ? "; it keeps your character " : "", welcome.known ? welcome.name : "");
    load_my_character();
    if (g_have_mine) {
        log_line("connecting to %s with %s%s", g_join_address, g_mine.name, g_follow_in_level ? ", from the level it was in" : "");
        g_follow_in_level = false;
        post_connect(g_join_address, 1.0f);
    } else {
        g_need_character = true;
        g_open_creator = true;
        log_line("you have no character in this campaign: opening the character creator; the game connects to the host once it is made");
    }
}

static uintptr_t ui_state_changed_hook(void* self, void* a2, void* state, void* a4) {
    int new_state = state ? field<int>(state, 8) : -1;
    if (g_trace) {
        log_line("UI state changes to %d (UI system %p, record %p, a2 %p); stack:", new_state, self, state, a2);
        log_stack();
    }
    // A HUD made after a change of state starts without the ring (see party_hud_update_hook).
    g_portraits_refresh_at = GetTickCount64() + 2000;
    g_portraits_refreshes = 4;
    if (new_state == kUiStateFrontend && g_connect_at_menu) {
        g_connect_at_menu = false;
        log_line("back in the main menu: connecting to %s in %.0f seconds", g_join_address, kJoinDelay);
        post_connect(g_join_address, kJoinDelay);
    }
    if (new_state == kUiStateFrontend && g_follow_host) {
        g_follow_host = false;
        log_line("back in the main menu: waiting for the host's new level");
        start_asking_host(kJoinDelay);
    }
    if (new_state == kUiStatePlaying && g_following) {
        g_following = false;
        log_line("followed the host into its new level");
    }
    if (new_state == kUiStatePlaying && g_joined) {
        g_unblock_tries = 0;
        g_unblock_last = 0;
        g_unblock_from = GetTickCount64();
        g_ui_start_at = g_unblock_from + 2500;
        post_ui_tick(3.0f);  // the UI may get no other message for minutes
    }
    return g_ui_state_changed(self, a2, state, a4);
}

// Setup.
void install_ui_state_watch() {
    g_ui_state_changed = (UiStateChangedFn)kUiStateChanged;
    if ((uintptr_t)((void**)kUiStateListenerMethods)[5] != kUiStateChanged ||
        !replace_method(kUiStateListenerMethods, 5, (void*)ui_state_changed_hook))
        log_line("cannot watch the UI state: a guest will not get its input back");
}

// Diagnostics (ANCHOR_TRACE): every message the client's party manager handles.
const uintptr_t kClientPartyMethods = 0x141E63BB0;  // method table at client party manager + 0x178
const uintptr_t kClientPartyHandler = 0x143424467;  // entry 0: (client party manager + 0x178, message)
static ClientPartyHandlerFn g_client_party_handler = nullptr;
static int g_client_party_logged = 0;

static uintptr_t client_party_handler_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    // Ticking messages would flood the log: only the party manager's own category, and a bounded number.
    if (category == 0x99B68D58 && g_client_party_logged++ < 200)
        log_line("client party message type %08x: +0x40 %08x +0x44 %08x +0x48 %08x +0x50 %016llx", type,
                 field<uint32_t>(message, 0x40), field<uint32_t>(message, 0x44), field<uint32_t>(message, 0x48),
                 (unsigned long long)field<uint64_t>(message, 0x50));
    return g_client_party_handler(self, message);
}

// Setup, with ANCHOR_TRACE.
void install_client_party_trace() {
    g_client_party_handler = (ClientPartyHandlerFn)kClientPartyHandler;
    if ((uintptr_t)((void**)kClientPartyMethods)[0] != kClientPartyHandler ||
        !replace_method(kClientPartyMethods, 0, (void*)client_party_handler_hook))
        log_line("cannot watch the client's party messages");
}

}  // namespace anchor
