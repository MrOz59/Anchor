// The UI: its messages, the UI graphs (HUD, overlay), the HUD's visibility, the pause, and a
// property trace.

#pragma once

#include "core.h"

namespace anchor {

const int kUiGraphRunning = 0x40;  // byte; entity +0x28 data, data +0x28 graph asset, asset +0x10 name
typedef uintptr_t (*EntityEventFn)(void* entity, void* event);
extern EntityEventFn g_ui_graph_event;
extern void* g_ui_graphs[256];
extern int g_ui_graph_count;
const char* ui_graph_name(void* entity);
uint32_t event_id(const char* name);
extern volatile bool g_hud_visible;
extern volatile bool g_hud_seen;
extern bool g_screen_answer_off;
extern bool g_paperdoll_native;
void hold_pause_off(char* ui);
void install_ui();
void check_ui_trace();

}  // namespace anchor
