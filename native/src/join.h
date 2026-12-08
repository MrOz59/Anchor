// A guest joining: from the main menu to the host's campaign, the hello, and undoing the level's
// blocks (audio, input) when its game starts.

#pragma once

#include "core.h"

namespace anchor {

// The client's fade manager has one channel per kind of fade, as the level's FadeEntityData flags name
// them: 1 screen, 5 UI, 7 audio, 8 movie, 9 rumble, 10 input block. A level starts with a fade entity
// that fades out the audio and blocks the input, and fades them back in once the player has spawned
// from the save. A guest never loads the save, so on the guest both stay faded out: no sound, and
// every key is ignored (the input reader drops all bindings while channel 10 is above zero). After
// the guest's UI starts playing, the DLL asks the fade manager to fade both back in, for a minute at
// most, so that the level's own fades later on are left alone.
const uintptr_t kFadeManager = 0x1429CB358;  // pointer to the client's fade manager
extern ULONGLONG g_ui_start_at;
extern ULONGLONG g_portraits_refresh_at;
extern int g_portraits_refreshes;
void unblock_guest();

// Join from the main menu (ANCHOR=join:<address>): the guest starts like single player. The player
// presses a key on the title screen, as for single player: that signs the user in, which binds the
// keyboard or controller and loads the profile, and the UI enters the frontend. Without it the game
// shows no HUD and ignores every key. A few seconds after the frontend is entered the client is told
// to connect, with the message a client started with -Client.ServerIp posts.
const uint32_t kUiCategory = 0x005973B9;
const uint32_t kUiEnterFrontend = 0x4C885C74;  // UIEnterFrontendMessage
const float kJoinDelay = 3.0f;                 // seconds after entering the frontend
extern char g_join_address[64];
extern bool g_join_posted;
void post_ui_tick(float delay);
extern bool g_connect_at_menu;
void post_exit_to_menu();

// Guest, in the main menu: asks the host which campaign it plays, from a socket of its own, before
// connecting. With a character of its own in that campaign the guest connects at once; without one it
// makes one first (see keep_new_character). Called on the UI's thread; it waits a moment for the
// answer, and comes back a second later when there is none.
enum HelloState { kNoHello, kAskingHost, kHostAnswered };
extern HelloState g_hello;
extern ULONGLONG g_hello_next;
extern bool g_open_creator;
void start_asking_host(float delay);
bool parse_address(const char* text, sockaddr_in& address);
bool from_host(const sockaddr_in& from);
void ask_host();
void install_ui_state_watch();
void install_client_party_trace();

}  // namespace anchor
