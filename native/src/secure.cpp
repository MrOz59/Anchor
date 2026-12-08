// The players' datagrams, sealed. Every datagram that leaves a twin socket or the guest's hello
// socket, the game's packets and the DLLs' own, is encrypted and authenticated with the key that
// every player sets as ANCHOR_KEY (format in seal.h). A datagram that does not open with it, or
// that came already, is dropped before the game or the DLL reads any of it: without this, anyone who
// reaches the port could feed the game's packet readers, and the DLL's, whatever they like, and read
// everything the players' games say to each other.

#include "secure.h"
#include "log.h"
#include "seal.h"

#include <bcrypt.h>

namespace anchor {

const int kMaxSealed = 2048;  // a sealed datagram of the game (kMaxPacket bytes) and more fit

static uint8_t g_master[32];
static uint64_t g_sender;  // this game's sender id
static uint8_t g_sender_key[32];
static volatile LONG64 g_counter = 0;

// The senders whose datagrams opened, with their keys and what came from each. One enters only
// with a datagram that opens, so that datagrams without the key cannot push the real ones out.
struct KnownSender {
    uint64_t id;
    uint8_t key[32];
    ReplayWindow window;
    ULONGLONG seen_at;
};
static KnownSender g_known[32];
static int g_known_count = 0;
static CRITICAL_SECTION g_seal_lock;
// Datagrams refused, by why: not sealed, not opening with this key, a counter seen already, a
// counter older than the window.
enum Refusal { kUnsealed, kWrongKey, kAgain, kTooLate, kTooBig, kRefusalKinds };
static const char* const kRefusalNames[kRefusalKinds] = {"not sealed (is ANCHOR_KEY set on that game?)",
                                                          "does not open with this key (is ANCHOR_KEY the same on both games?)",
                                                          "came already", "older than the replay window", "too big"};
static volatile LONG g_refused[kRefusalKinds] = {};
static LONG g_refused_reported[kRefusalKinds] = {};
static volatile LONGLONG g_refused_report_at = 0;

static void install_netem();

bool install_seal() {
    char passphrase[256] = "";
    DWORD length = GetEnvironmentVariableA("ANCHOR_KEY", passphrase, sizeof passphrase);
    if (!length || length >= sizeof passphrase || length < 8) {
        SecureZeroMemory(passphrase, sizeof passphrase);
        log_line(!length ? "ANCHOR_KEY is not set: set the same passphrase (8 characters or more) on every player's game. Doing nothing"
                         : "ANCHOR_KEY must have 8 to 255 characters. Doing nothing");
        return false;
    }
    void* work = VirtualAlloc(nullptr, (SIZE_T)kKeyWorkBlocks * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!work) {
        SecureZeroMemory(passphrase, sizeof passphrase);
        log_line("no memory to make the key from ANCHOR_KEY. Doing nothing");
        return false;
    }
    ULONGLONG start = GetTickCount64();
    derive_master_key(passphrase, g_master, work);
    SecureZeroMemory(work, (SIZE_T)kKeyWorkBlocks * 1024);
    VirtualFree(work, 0, MEM_RELEASE);
    SecureZeroMemory(passphrase, sizeof passphrase);
    struct {
        uint8_t random[32];
        LARGE_INTEGER counter;
        FILETIME time;
        ULONGLONG tick;
        DWORD process, thread;
        void* stack;
    } seed = {};
    if (BCryptGenRandom(nullptr, seed.random, sizeof seed.random, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        log_line("no random number for this game's sender id. Doing nothing");
        return false;
    }
    QueryPerformanceCounter(&seed.counter);
    GetSystemTimePreciseAsFileTime(&seed.time);
    seed.tick = GetTickCount64();
    seed.process = GetCurrentProcessId();
    seed.thread = GetCurrentThreadId();
    seed.stack = &seed;
    g_sender = sender_id_from(&seed, sizeof seed);
    SecureZeroMemory(&seed, sizeof seed);
    sender_key(g_master, g_sender, g_sender_key);
    InitializeCriticalSection(&g_seal_lock);
    install_netem();
    log_line("datagrams are sealed with the key from ANCHOR_KEY (made in %llu ms); this game's sender id is %016llx",
             (unsigned long long)(GetTickCount64() - start), (unsigned long long)g_sender);
    return true;
}

// Test aid (ANCHOR_NETEM="loss=5,delay=60,jitter=20,dup=1"): what a real network does to this game's
// outgoing datagrams, on one machine where they never leave the loopback: a share of them lost (%), a
// delay drawn for each in delay ± jitter (ms), so that they also come out of order, and a share sent
// twice (%). Set on both games, it covers both directions. A thread of its own sends each datagram
// when it is due.
struct Netem {
    int loss, delay, jitter, dup;  // %, ms, ms, %
};
struct Delayed {
    LONGLONG due;  // QueryPerformanceCounter ticks
    SOCKET udp;
    sockaddr_in to;
    int size;
    uint8_t bytes[kMaxSealed];
};
const int kDelayedMax = 2048;
static Netem g_netem = {};
static bool g_netem_on = false;
static Delayed* g_delayed = nullptr;  // kDelayedMax slots; size 0 = free
static CRITICAL_SECTION g_netem_lock;
static HANDLE g_netem_wake = nullptr;
static LONGLONG g_ticks_per_ms = 1;
static uint64_t g_netem_random = 0;
static unsigned g_netem_lost = 0, g_netem_full = 0;

static uint32_t netem_draw(uint32_t below) {  // with g_netem_lock held
    g_netem_random ^= g_netem_random << 13;
    g_netem_random ^= g_netem_random >> 7;
    g_netem_random ^= g_netem_random << 17;
    return below ? (uint32_t)(g_netem_random % below) : 0;
}

static DWORD WINAPI netem_thread(void*) {
    for (;;) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        LONGLONG next = 0;
        EnterCriticalSection(&g_netem_lock);
        for (int i = 0; i < kDelayedMax; i++) {
            Delayed& one = g_delayed[i];
            if (!one.size) continue;
            if (one.due <= now.QuadPart) {
                sendto(one.udp, (const char*)one.bytes, one.size, 0, (const sockaddr*)&one.to, sizeof one.to);
                one.size = 0;
            } else if (!next || one.due < next) {
                next = one.due;
            }
        }
        LeaveCriticalSection(&g_netem_lock);
        DWORD wait = next ? (DWORD)((next - now.QuadPart) / g_ticks_per_ms) : INFINITE;
        WaitForSingleObject(g_netem_wake, wait);
    }
    return 0;
}

static void install_netem() {
    char text[128] = "";
    if (!GetEnvironmentVariableA("ANCHOR_NETEM", text, sizeof text)) return;
    for (char* part = strtok(text, ", "); part; part = strtok(nullptr, ", ")) {
        int value = 0;
        if (sscanf(part, "loss=%d", &value) == 1) g_netem.loss = value;
        else if (sscanf(part, "delay=%d", &value) == 1) g_netem.delay = value;
        else if (sscanf(part, "jitter=%d", &value) == 1) g_netem.jitter = value;
        else if (sscanf(part, "dup=%d", &value) == 1) g_netem.dup = value;
    }
    g_delayed = (Delayed*)calloc(kDelayedMax, sizeof(Delayed));
    if (!g_delayed) return;
    LARGE_INTEGER frequency, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    g_ticks_per_ms = frequency.QuadPart / 1000 ? frequency.QuadPart / 1000 : 1;
    g_netem_random = (uint64_t)now.QuadPart | 1;
    InitializeCriticalSection(&g_netem_lock);
    g_netem_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_netem_wake || !CreateThread(nullptr, 0, netem_thread, nullptr, 0, nullptr)) return;
    g_netem_on = true;
    log_line("test aid: this game's datagrams go out through a simulated network: %d%% lost, %d ms +- %d ms, %d%% twice",
             g_netem.loss, g_netem.delay, g_netem.jitter, g_netem.dup);
}

// A sealed datagram into the simulated network: kept until it is due, or lost.
static void netem_send(SOCKET udp, const uint8_t* datagram, int size, const sockaddr_in& to) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    EnterCriticalSection(&g_netem_lock);
    int copies = netem_draw(100) < (uint32_t)g_netem.loss ? 0 : netem_draw(100) < (uint32_t)g_netem.dup ? 2 : 1;
    if (!copies) g_netem_lost++;
    for (int k = 0, slot = 0; k < copies; k++) {
        while (slot < kDelayedMax && g_delayed[slot].size) slot++;
        if (slot == kDelayedMax) {
            g_netem_full++;
            break;
        }
        int spread = 2 * g_netem.jitter + 1;
        int ms = g_netem.delay - g_netem.jitter + (int)netem_draw((uint32_t)spread);
        Delayed& one = g_delayed[slot];
        one.due = now.QuadPart + (LONGLONG)(ms > 0 ? ms : 0) * g_ticks_per_ms;
        one.udp = udp;
        one.to = to;
        memcpy(one.bytes, datagram, size);
        one.size = size;
    }
    LeaveCriticalSection(&g_netem_lock);
    SetEvent(g_netem_wake);
}

int send_sealed(SOCKET udp, const void* data, int size, const sockaddr_in& to) {
    uint8_t datagram[kMaxSealed];
    int sealed = seal(g_sender_key, g_sender, (uint64_t)InterlockedIncrement64(&g_counter), data, size, datagram, sizeof datagram);
    if (sealed < 0) return SOCKET_ERROR;
    if (g_netem_on) {
        netem_send(udp, datagram, sealed, to);
        return size;
    }
    return sendto(udp, (const char*)datagram, sealed, 0, (const sockaddr*)&to, sizeof to) == sealed ? size : SOCKET_ERROR;
}

// Refuses a datagram: the first three of each kind are told with their sender, then every 10 seconds
// how many more came.
static int refuse(const sockaddr_in& from, Refusal why) {
    LONG count = InterlockedIncrement(&g_refused[why]);
    if (count <= 3) {
        const uint8_t* ip = (const uint8_t*)&from.sin_addr;
        log_line("refused a datagram from %d.%d.%d.%d:%d: %s", ip[0], ip[1], ip[2], ip[3], ntohs(from.sin_port), kRefusalNames[why]);
    }
    ULONGLONG now = GetTickCount64();
    LONGLONG last = g_refused_report_at;
    if ((LONGLONG)now - last >= 10000 && InterlockedCompareExchange64(&g_refused_report_at, (LONGLONG)now, last) == last) {
        for (int kind = 0; kind < kRefusalKinds; kind++) {
            LONG total = g_refused[kind];
            if (total > 3 && total != g_refused_reported[kind])
                log_line("datagrams refused since the last report: %ld %s (%ld in all)", total - g_refused_reported[kind], kRefusalNames[kind], total);
            g_refused_reported[kind] = total;
        }
    }
    return kRefused;
}

int receive_opened(SOCKET udp, char* buffer, int capacity, sockaddr_in& from) {
    uint8_t datagram[kMaxSealed];
    int from_size = sizeof from;
    from = {};
    int got = recvfrom(udp, (char*)datagram, sizeof datagram, 0, (sockaddr*)&from, &from_size);
    if (got == SOCKET_ERROR) return WSAGetLastError() == WSAEMSGSIZE ? refuse(from, kTooBig) : kNothingToRead;
    if (from_size != sizeof from) return kRefused;
    uint64_t sender, counter;
    if (!sealed_header(datagram, got, &sender, &counter)) return refuse(from, kUnsealed);
    EnterCriticalSection(&g_seal_lock);
    KnownSender* known = nullptr;
    for (int i = 0; i < g_known_count && !known; i++)
        if (g_known[i].id == sender) known = &g_known[i];
    KnownSender fresh = {};
    if (!known) {
        fresh.id = sender;
        sender_key(g_master, sender, fresh.key);
    }
    KnownSender& entry = known ? *known : fresh;
    int why = -1;
    int size = -1;
    ReplayVerdict verdict = replay_check(entry.window, counter);
    if (verdict != kFresh) {
        why = verdict == kSeen ? kAgain : kTooLate;
    } else if ((size = open_sealed(entry.key, datagram, got, (uint8_t*)buffer, capacity)) < 0) {
        why = kWrongKey;
    } else {
        replay_mark(entry.window, counter);
        entry.seen_at = GetTickCount64();
        if (!known) {
            int slot = g_known_count;
            if (slot == (int)(sizeof g_known / sizeof *g_known)) {  // the one heard from longest ago goes
                slot = 0;
                for (int i = 1; i < g_known_count; i++)
                    if (g_known[i].seen_at < g_known[slot].seen_at) slot = i;
            } else {
                g_known_count++;
            }
            g_known[slot] = fresh;
        }
    }
    LeaveCriticalSection(&g_seal_lock);
    SecureZeroMemory(fresh.key, sizeof fresh.key);
    return why >= 0 ? refuse(from, (Refusal)why) : size;
}

}  // namespace anchor
