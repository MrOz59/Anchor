// Diagnostics: sub-levels, how the server is made (ANCHOR_SPAWN_FLAGS), and the network messages
// each game sends (ANCHOR_TRAFFIC=1).

#include "diag.h"
#include "log.h"

namespace anchor {

// Diagnostics (ANCHOR_TRACE): the sub-level bundle protocol. The server asks clients to load bundles
// (SubLevelToClientLoadRequestsMessage 67772B37/29A75D1A: +0x40 level, +0x45 flag, +0x48 requests of
// 0x38, count at -4) and waits for each one's SubLevelFromClientSubLevelLoadedMessage (9584DD06).
// Server listener entry 0x141FADF00 (0x143B5A072), client listener entry 0x141F65640 (0x1439A3EBC).
typedef uintptr_t (*SubLevelListenerFn)(void* self, void* message);
GAME uintptr_t kServerSubLevelEntry = 0x141FADF00, kServerSubLevel = 0x143B5A072;
GAME uintptr_t kClientSubLevelEntry = 0x141F65640, kClientSubLevel = 0x1439A3EBC;
static SubLevelListenerFn g_server_sublevel = nullptr, g_client_sublevel = nullptr;

static uintptr_t server_sublevel_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    if (field<uint32_t>(message, 8) == 0x67772B37)
        log_line("sub-levels: server gets %08x from connection %p: +40 %d +44 %08x +48 %p", type, field<void*>(message, 0x28),
                 field<int32_t>(message, 0x40), field<uint32_t>(message, 0x44), field<void*>(message, 0x48));
    return g_server_sublevel(self, message);
}

static uintptr_t client_sublevel_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    if (field<uint32_t>(message, 8) == 0x67772B37) {
        char* requests = field<char*>(message, 0x48);
        log_line("sub-levels: client gets %08x: +40 %d +44 %02x %02x, %d requests", type, field<int32_t>(message, 0x40),
                 field<uint8_t>(message, 0x44), field<uint8_t>(message, 0x45), requests && type == 0x29A75D1A ? *(int*)(requests - 4) : -1);
    }
    return g_client_sublevel(self, message);
}

// Setup, with ANCHOR_TRACE.
void install_sublevel_trace() {
    g_client_sublevel = (SubLevelListenerFn)kClientSubLevel;
    if (*(uintptr_t*)kClientSubLevelEntry != kClientSubLevel || !replace_method(kClientSubLevelEntry, 0, (void*)client_sublevel_hook))
        log_line("diagnostics: cannot watch the client's sub-levels");
    if (!g_host) return;
    g_server_sublevel = (SubLevelListenerFn)kServerSubLevel;
    if (*(uintptr_t*)kServerSubLevelEntry != kServerSubLevel || !replace_method(kServerSubLevelEntry, 0, (void*)server_sublevel_hook))
        log_line("diagnostics: cannot watch the server's sub-levels");
}

// Diagnostics (ANCHOR_TRACE): how the campaign's server is made. The object that holds the server
// (+0x48; two classes, tables 0x141D5E1B0 and 0x141D5E410) fills a ServerSpawnInfo in its method 2
// (0x142EDFC73, or 0x142EDFC24 which calls it) and makes the server from it (0x143B54ECB). Kyber's SDK
// for a later Frostbite has the layout: fileSystem, damageArbitrator, playerManager, levelSetup,
// tickFrequency (+0x20, as here), then the bytes isSinglePlayer, isLocalHost, isDedicated, isEncrypted,
// isCoop, isMenu, keepResources. The DLL logs the whole info before and after.
typedef uintptr_t (*MakeServerFn)(void* holder, void* info);
GAME uintptr_t kMakeServerEntries[2] = {0x141D5E1C0, 0x141D5E420};
GAME uintptr_t kMakeServers[2] = {0x142EDFC73, 0x142EDFC24};
static MakeServerFn g_make_servers[2] = {};

static void log_block(const char* what, const void* at, int size) {
    char line[16 * 20];
    for (int row = 0; row < size; row += 0x20) {
        int used = 0;
        for (int i = row; i < row + 0x20 && i < size; i += 8)
            used += snprintf(line + used, sizeof line - used, " %016llx", (unsigned long long)*(const uint64_t*)((const char*)at + i));
        log_line("  %s +%02x:%s", what, row, line);
    }
}

// The spawn info is filled by 0x1439A74E1 (this = the client object): +0x18 level setup (client +0x368),
// +0x24 isSinglePlayer (the client's game type +0x3F4 is 0 or 2), +0x25 isLocalHost (client +0x3FD),
// +0x26 isDedicated, +0x27 isEncrypted, +0x28 isCoop (client +0x3FE), +0x29 isMenu (the level
// description's IsMenu). The campaign's server is made single player and local host. The server keeps
// isSinglePlayer at +0x63 and isDedicated at +0x64.
// Experiments (ANCHOR_SPAWN_FLAGS="24=0,25=0,28=1"): those bytes are changed for servers that are not
// the main menu's, before the server is made.
static char g_spawn_flags[64] = "";

static void override_spawn_flags(char* info) {
    if (!g_spawn_flags[0] || field<uint8_t>(info, 0x29)) return;
    for (const char* at = g_spawn_flags; *at;) {
        char* end = nullptr;
        long offset = strtol(at, &end, 16);
        if (!end || *end != '=') break;
        long value = strtol(end + 1, &end, 10);
        if (offset >= 0x24 && offset <= 0x2A) {
            log_line("  experiment: spawn info +%02lx = %ld (was %d)", offset, value, field<uint8_t>(info, offset));
            field<uint8_t>(info, offset) = (uint8_t)value;
        }
        at = *end == ',' ? end + 1 : end;
    }
}

template <int N>
uintptr_t make_server_hook(void* holder, void* info) {
    log_line("the campaign's server is made (holder %p, class %d, called from %p); its spawn info %p before:", holder, N,
             __builtin_return_address(0), info);
    log_block("info", info, 0x80);
    override_spawn_flags((char*)info);
    uintptr_t result = g_make_servers[N](holder, info);
    void* server = field<void*>(holder, 0x48);
    log_line("  after (server %p):", server);
    log_block("info", info, 0x80);
    if (server) log_block("server", server, 0x100);
    return result;
}

// Setup: with ANCHOR_TRACE, or with ANCHOR_SPAWN_FLAGS set.
void install_server_trace() {
    GetEnvironmentVariableA("ANCHOR_SPAWN_FLAGS", g_spawn_flags, sizeof g_spawn_flags);
    if (!g_trace && !g_spawn_flags[0]) return;
    void* hooks[2] = {(void*)make_server_hook<0>, (void*)make_server_hook<1>};
    for (int i = 0; i < 2; i++) {
        g_make_servers[i] = (MakeServerFn)kMakeServers[i];
        if (*(uintptr_t*)kMakeServerEntries[i] != kMakeServers[i] || !replace_method(kMakeServerEntries[i], 0, hooks[i]))
            log_line("diagnostics: cannot watch how the server is made (%d)", i);
    }
}

// Diagnostics (ANCHOR_TRAFFIC=1): which network messages each game sends. A message's method +0x10
// says where it goes (1 = server to clients, 2 = client to server; the server's send-to-all loop asks it
// for each connection); in every network message's table it is replaced by a function that counts the
// message and gives the same answer. Each type is logged the first 30 times, then counted, and the counts
// are logged every 30 s. Names: tools/re/names.py --log.
#include "traffic_tables.h"
struct TrafficCount {
    uint32_t category, type, count, reported;
    uint8_t direction;
};
static TrafficCount g_traffic[1024];
static volatile LONG g_traffic_lock = 0;
static bool g_traffic_on = false;
static ULONGLONG g_traffic_report_at = 0;

static void count_traffic(void* message, uint8_t direction) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    while (InterlockedCompareExchange(&g_traffic_lock, 1, 0)) YieldProcessor();
    TrafficCount* entry = nullptr;
    for (uint32_t i = 0, at = (type * 2654435761u) >> 22; i < 1024 && !entry; i++, at = (at + 1) & 1023)
        if (!g_traffic[at].count || (g_traffic[at].type == type && g_traffic[at].direction == direction)) entry = &g_traffic[at];
    uint32_t count = 0;
    if (entry) {
        entry->category = category, entry->type = type, entry->direction = direction;
        count = ++entry->count;
    }
    InterlockedExchange(&g_traffic_lock, 0);
    if (count && count <= 30)
        log_line("traffic %s %08x/%08x (%u)%s", direction == 1 ? "to clients" : "to server", category, type, count,
                 count == 30 ? ": counted from now on" : "");
}

extern "C" uint32_t traffic_to_clients(void* message) {
    count_traffic(message, 1);
    return 1;
}

extern "C" uint32_t traffic_to_server(void* message) {
    count_traffic(message, 2);
    return 2;
}

void report_traffic() {
    ULONGLONG now = GetTickCount64();
    if (!g_traffic_on || now < g_traffic_report_at) return;
    g_traffic_report_at = now + 30000;
    char line[900];
    int used = 0;
    while (InterlockedCompareExchange(&g_traffic_lock, 1, 0)) YieldProcessor();
    for (TrafficCount& entry : g_traffic)
        if (entry.count > 30 && entry.count > entry.reported && used < (int)sizeof line - 40) {
            used += snprintf(line + used, sizeof line - used, " %s%08x x%u", entry.direction == 1 ? ">" : "<", entry.type,
                             entry.count - entry.reported);
            entry.reported = entry.count;
        }
    InterlockedExchange(&g_traffic_lock, 0);
    if (used) log_line("traffic in the last 30 s (> to clients, < to server):%s", line);
}

// What method 2 of a message table is when it only says which way the message goes (1 or 2).
GAME uintptr_t kToClients = 0x144EA9757, kToServer = 0x144E808D0;

static void watch_traffic() {
    int hooked = 0;
    for (const TrafficTable& t : kTrafficTables) {
        uintptr_t expected = t.direction == 1 ? kToClients : kToServer;
        if (((uintptr_t*)t.table)[2] != expected) continue;
        if (replace_method(t.table, 2, t.direction == 1 ? (void*)traffic_to_clients : (void*)traffic_to_server)) hooked++;
    }
    g_traffic_on = hooked > 0;
    log_line("traffic: watching %d of %d network message types", hooked, (int)(sizeof kTrafficTables / sizeof kTrafficTables[0]));
}

// Setup, with ANCHOR_TRAFFIC=1.
void install_traffic() {
    char traffic[8] = "";
    if (GetEnvironmentVariableA("ANCHOR_TRAFFIC", traffic, sizeof traffic) && traffic[0] == '1') watch_traffic();
}

}  // namespace anchor
