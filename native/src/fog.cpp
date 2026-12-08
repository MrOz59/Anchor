// A map's fog of war on a guest's game, and the map screen's answer.

#include "fog.h"
#include "log.h"
#include "side_channel.h"

namespace anchor {

// The map screen asks the server for the shown map's fog (BWMapFogDataRequestedMessage), and the
// server answers with BWMapFogDataSentMessage: +0x40 map id, +0x44 compressed flag, +0x48 a pointer to
// the fog's bytes in the server's memory. Its network write sends that pointer as a plain 64-bit
// number (0x144B41858), so on a guest's game it pointed at whatever the guest had there, and the map
// showed striped garbage for its fog. The server keeps each map's fog in a tree at its map manager's
// listener + 0x4A0 (anchor +8, root +0x18; node key +0x18 = map id, record +0x20: u8 compressed,
// u32 size at +4, bytes at +0x10). The guest's DLL holds the answer back, asks the host's DLL for that
// map's bytes, and gives the answer to its game with its own copy once they all came. The bytes
// travel packed (PackBits): an uncompressed fog is megabytes of mostly zeros.

const uint32_t kFogChunk = 1200;
const uint32_t kFogMax = 8 << 20;  // packed
const int kMapFogTree = 0x4A0;
static void* volatile g_map_listener = nullptr;  // host: the server map manager's listener (this of its handler)

static uint32_t pack_bits(const uint8_t* in, uint32_t size, uint8_t* out) {
    uint32_t at = 0, written = 0;
    while (at < size) {
        uint32_t run = 1;
        while (at + run < size && run < 128 && in[at + run] == in[at]) run++;
        if (run >= 3) {
            out[written++] = (uint8_t)(257 - run);
            out[written++] = in[at];
            at += run;
            continue;
        }
        uint32_t literal = 0;
        while (at + literal < size && literal < 128) {
            if (at + literal + 2 < size && in[at + literal] == in[at + literal + 1] && in[at + literal] == in[at + literal + 2]) break;
            literal++;
        }
        out[written++] = (uint8_t)(literal - 1);
        memcpy(out + written, in + at, literal);
        written += literal;
        at += literal;
    }
    return written;
}

// The unpacked size, or 0 when the bytes are not well formed; writes only when out is given.
static uint32_t unpack_bits(const uint8_t* in, uint32_t size, uint8_t* out, uint32_t limit) {
    uint32_t at = 0, written = 0;
    while (at < size) {
        uint8_t head = in[at++];
        if (head < 128) {
            uint32_t literal = head + 1u;
            if (at + literal > size || written + literal > limit) return 0;
            if (out) memcpy(out + written, in + at, literal);
            at += literal;
            written += literal;
        } else if (head > 128) {
            uint32_t run = 257u - head;
            if (at >= size || written + run > limit) return 0;
            if (out) memset(out + written, in[at], run);
            at++;
            written += run;
        }
    }
    return written;
}

// Host: one map's fog record in the server, or null.
static char* fog_record(uint32_t map) {
    char* listener = (char*)g_map_listener;
    if (!listener) return nullptr;
    char* tree = listener + kMapFogTree;
    char* anchor = tree + 8;
    char* node = (char*)(*(uintptr_t*)(tree + 0x18) & ~(uintptr_t)1);
    for (int depth = 0; node && node != anchor && depth < 64; depth++) {
        int32_t key = *(int32_t*)(node + 0x18);
        if (key == (int32_t)map) return node + 0x20;
        node = (char*)(*(uintptr_t*)(node + (key < (int32_t)map ? 0 : 8)) & ~(uintptr_t)1);
    }
    return nullptr;
}

// Host: the latest fog a guest asked for, packed.
struct FogSnapshot {
    uint32_t map, request, flag, size;
    char* data;
};
static FogSnapshot g_fog_sent = {};

void send_fog(SOCKET udp, const sockaddr_in& to, uint32_t map, uint32_t request, uint32_t first) {
    if (!g_fog_sent.data || g_fog_sent.map != map || g_fog_sent.request != request) {
        char* record = fog_record(map);
        uint32_t raw = record ? *(uint32_t*)(record + 4) : 0;
        const uint8_t* bytes = record ? *(const uint8_t**)(record + 0x10) : nullptr;
        if (!record || !bytes || !raw || raw > kFogMax) {
            log_line("map fog: a guest asked for map %u, which the server has no fog for", map);
            return;
        }
        uint8_t* packed = (uint8_t*)malloc(raw + raw / 128 + 16);
        if (!packed) return;
        free(g_fog_sent.data);
        g_fog_sent = {map, request, *(uint8_t*)record, pack_bits(bytes, raw, packed), (char*)packed};
        log_line("map fog: map %u for a guest: %u bytes (%s), %u packed", map, raw, g_fog_sent.flag ? "compressed" : "raw", g_fog_sent.size);
    }
    char datagram[9 + 24 + kFogChunk];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kFog;
    uint32_t pieces = (g_fog_sent.size + kFogChunk - 1) / kFogChunk;
    for (uint32_t piece = first; piece < first + 8 && piece < pieces; piece++) {
        uint32_t offset = piece * kFogChunk;
        uint32_t length = g_fog_sent.size - offset < kFogChunk ? g_fog_sent.size - offset : kFogChunk;
        uint32_t head[6] = {map, request, g_fog_sent.flag, g_fog_sent.size, offset, length};
        memcpy(datagram + 9, head, sizeof head);
        memcpy(datagram + 33, g_fog_sent.data + offset, length);
        sendto(udp, datagram, 33 + length, 0, (const sockaddr*)&to, sizeof to);
    }
}

// Guest: the answer its game waits with, and the bytes coming for it.
struct FogWanted {
    void* listener;          // the map screen's listener (this of its handler)
    uint8_t answer[0x50];    // BWMapFogDataSentMessage as it came
    uint32_t map, request, flag, size;
    char* packed;            // the packed bytes coming
    uint8_t* pieces;
    bool waiting, complete;
    ULONGLONG since, asked;
};
static FogWanted g_fog = {};
static uint32_t g_fog_requests = 0;
static uint8_t* g_fog_bytes = nullptr;  // the last fog given to the game (it may still read them)

static uint32_t fog_first_missing() {
    uint32_t pieces = g_fog.packed ? (g_fog.size + kFogChunk - 1) / kFogChunk : 0, first = 0;
    while (first < pieces && g_fog.pieces[first]) first++;
    return first;
}

// Guest: one piece. Call with g_lock held.
void receive_fog(const char* data, int size) {
    uint32_t head[6];
    if (size < (int)sizeof head) return;
    memcpy(head, data, sizeof head);
    uint32_t map = head[0], request = head[1], total = head[3], offset = head[4], length = head[5];
    if (!g_fog.waiting || g_fog.complete || map != g_fog.map || request != g_fog.request || !total || total > kFogMax ||
        (int)(sizeof head + length) > size || offset + length > total || offset % kFogChunk)
        return;
    if (!g_fog.packed) {
        g_fog.packed = (char*)malloc(total);
        g_fog.pieces = (uint8_t*)calloc((total + kFogChunk - 1) / kFogChunk, 1);
        if (!g_fog.packed || !g_fog.pieces) {
            free(g_fog.packed);
            free(g_fog.pieces);
            g_fog.packed = nullptr;
            g_fog.pieces = nullptr;
            return;
        }
        g_fog.size = total;
        g_fog.flag = head[2];
    }
    if (total != g_fog.size) return;
    memcpy(g_fog.packed + offset, data + sizeof head, length);
    g_fog.pieces[offset / kFogChunk] = 1;
    g_fog.complete = fog_first_missing() * kFogChunk >= total;
}

// Guest: asks for the fog its game waits for, quickly while pieces are missing. Call with g_lock held.
void ask_fog(SOCKET udp, const sockaddr_in& host) {
    ULONGLONG now = GetTickCount64();
    if (!g_fog.waiting || g_fog.complete || now < g_fog.asked + 50) return;
    g_fog.asked = now;
    char ask[9 + 12];
    memcpy(ask, kSideMagic, 8);
    ask[8] = kAskFog;
    uint32_t values[3] = {g_fog.map, g_fog.request, fog_first_missing()};
    memcpy(ask + 9, values, sizeof values);
    sendto(udp, ask, sizeof ask, 0, (const sockaddr*)&host, sizeof host);
}
// Host: the server map manager's listener (entry 0x141E44B70, handler 0x14336BDC0), kept for the fog
// tree. Guest: the map screen's listener (entry 0x141E73D90, handler 0x1434847CF) holds the server's
// fog answer (AFC1E115) until the host's DLL sent the bytes, then gets it with the guest's own copy;
// after 8 s without them it gets the answer without fog.

const uintptr_t kServerMapListenerEntry = 0x141E44B70, kServerMapListener = 0x14336BDC0;
const uintptr_t kClientMapListenerEntry = 0x141E73D90, kClientMapListener = 0x1434847CF;
const uint32_t kFogDataSent = 0xAFC1E115;
const ULONGLONG kFogPatience = 8000;
static PaperdollListenerFn g_server_map_listener = nullptr, g_client_map_listener = nullptr;

static uintptr_t server_map_listener_hook(void* self, void* message) {
    g_map_listener = self;
    return g_server_map_listener(self, message);
}

static uintptr_t client_map_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 0xC) != kFogDataSent) return g_client_map_listener(self, message);
    EnterCriticalSection(&g_lock);
    free(g_fog.packed);
    free(g_fog.pieces);
    g_fog = {};
    g_fog.listener = self;
    memcpy(g_fog.answer, message, sizeof g_fog.answer);
    g_fog.map = field<uint32_t>(message, 0x40);
    g_fog.request = ++g_fog_requests;
    g_fog.waiting = true;
    g_fog.since = GetTickCount64();
    LeaveCriticalSection(&g_lock);
    return 0;
}

// Guest, from the party HUD's update (the client's thread): the held answer goes to the map screen.
void deliver_fog() {
    EnterCriticalSection(&g_lock);
    bool due = g_fog.waiting && (g_fog.complete || GetTickCount64() > g_fog.since + kFogPatience);
    FogWanted fog = g_fog;
    if (due) g_fog = {};
    LeaveCriticalSection(&g_lock);
    if (!due) return;
    alignas(16) uint8_t answer[sizeof fog.answer];
    memcpy(answer, fog.answer, sizeof answer);
    uint8_t* bytes = nullptr;
    uint32_t raw = fog.complete ? unpack_bits((const uint8_t*)fog.packed, fog.size, nullptr, kFogMax * 4) : 0;
    if (raw && (bytes = (uint8_t*)malloc(raw)) && unpack_bits((const uint8_t*)fog.packed, fog.size, bytes, raw) == raw) {
        field<uint8_t>(answer, 0x44) = (uint8_t)fog.flag;
        field<uint8_t*>(answer, 0x48) = bytes;
        log_line("map fog: map %u from the host: %u bytes (%s)", fog.map, raw, fog.flag ? "compressed" : "raw");
    } else {
        free(bytes);
        bytes = nullptr;
        field<uint8_t*>(answer, 0x48) = nullptr;
        log_line("map fog: the host did not send map %u's fog: the map is shown without it", fog.map);
    }
    free(fog.packed);
    free(fog.pieces);
    g_client_map_listener(fog.listener, answer);
    free(g_fog_bytes);
    g_fog_bytes = bytes;
}

void watch_maps(bool host) {
    if (host) {
        g_server_map_listener = (PaperdollListenerFn)kServerMapListener;
        if (*(uintptr_t*)kServerMapListenerEntry != kServerMapListener ||
            !replace_method(kServerMapListenerEntry, 0, (void*)server_map_listener_hook))
            log_line("cannot reach the map's fog: a guest's map shows garbage for it");
        return;
    }
    g_client_map_listener = (PaperdollListenerFn)kClientMapListener;
    if (*(uintptr_t*)kClientMapListenerEntry != kClientMapListener ||
        !replace_method(kClientMapListenerEntry, 0, (void*)client_map_listener_hook))
        log_line("cannot reach the map screen: your map shows garbage for the fog");
}

}  // namespace anchor
