// Plot flags on a guest's game, which has no plot system.

#include "plot.h"
#include "log.h"

namespace anchor {

// Plot flags (the campaign's state: quests, choices) on a guest. A single-player server keeps them to
// itself; a server that is not single player (ANCHOR_SPAWN_FLAGS=24=0) sends each change to every
// client (PlotPlotFlagValueUpdateMessageBase, category "Plot"). On the client the plot listener (table
// 0x142099660, entry 0x1440510E4; this +0x208 == 2 when ready) calls, for each flag in the message, the
// watchers registered for that flag's 16-byte key in a tree at +0x58 (node: children +0/+8, key +0x18,
// watcher object +0x28, function +0x30; root at +0x70). Objects of one watcher class (live table
// 0x141E5E250) register 0x14340595E for the flags in their data (0x14340FEEE) and drop the
// registrations in their destructor. On a guest some of them were destroyed and left registered: the
// object still has its abstract base's table (0x141F96A20) and the first flag change crashed the guest
// in that function. Before each flag change, such registrations get a function that does nothing.
const uintptr_t kPlotListenerMethods = 0x142099660, kPlotListener = 0x1440510E4;
const uint32_t kPlotCategory = 0x7C8AA342, kPlotFlagUpdate = 0x3B8C8CAD;
const uintptr_t kPlotWatcherCallback = 0x14340595E, kPlotWatcherBase = 0x141F96A20;
typedef uintptr_t (*PlotListenerFn)(void* self, void* message);
static PlotListenerFn g_plot_listener = nullptr;
static int g_plot_disarmed = 0;

static void plot_watcher_nothing(void*, void*) {}

static void disarm_dead_plot_watchers(char* listener) {
    char* stack[256];
    int depth = 0;
    char* root = (char*)(field<uintptr_t>(listener, 0x70) & ~(uintptr_t)1);
    if (root) stack[depth++] = root;
    while (depth) {
        char* node = stack[--depth];
        for (int child = 0; child < 2; child++) {
            char* next = field<char*>(node, child * 8);
            if (next && depth < 256) stack[depth++] = next;
        }
        if (field<uintptr_t>(node, 0x30) != kPlotWatcherCallback) continue;
        uintptr_t table = 0;
        SIZE_T got = 0;
        bool readable = ReadProcessMemory(GetCurrentProcess(), field<void*>(node, 0x28), &table, sizeof table, &got) && got == sizeof table;
        if (readable && table != kPlotWatcherBase) continue;
        field<void*>(node, 0x30) = (void*)plot_watcher_nothing;
        if (g_plot_disarmed++ < 20) log_line("plot: a watcher that no longer exists (%p) is left out of the flag changes", field<void*>(node, 0x28));
    }
}

static uintptr_t plot_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 8) == kPlotCategory && field<uint32_t>(message, 0xC) == kPlotFlagUpdate)
        disarm_dead_plot_watchers((char*)self);
    return g_plot_listener(self, message);
}

void watch_plot_flags() {
    g_plot_listener = (PlotListenerFn)kPlotListener;
    if (((uintptr_t*)kPlotListenerMethods)[0] != kPlotListener || !replace_method(kPlotListenerMethods, 0, (void*)plot_listener_hook))
        log_line("cannot watch the plot flags: a guest may crash on the first flag change");
}

}  // namespace anchor
