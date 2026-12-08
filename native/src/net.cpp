// UDP twins of the engine's memory sockets: the campaign's server reachable over the network, and a
// guest's client connected to it.

#include "net.h"
#include "secure.h"
#include "seal.h"
#include "backpack.h"
#include "characters.h"
#include "fog.h"
#include "join.h"
#include "journal.h"
#include "log.h"
#include "map.h"
#include "side_channel.h"

namespace anchor {

// The engine writes packets in one of two encodings, chosen by this byte. A process that runs the
// campaign's server sets it (0x143B608AF), so that server and local client exchange plain values.
// A process without a server leaves it clear and uses the compact encoding of the official
// multiplayer. Both ends of a connection must agree, so a guest takes the host's setting.
const uintptr_t kPlainEncoding = 0x1429067C0;

// A client tells the server how many bytes per second it wants to receive, and how often; the
// server then sends frames of rate / frequency bytes. The client's network object copies these
// when it is made (0x1439F58DE): a client of the host's own server gets the NetworkSettings frame
// sizes at 100 Hz, any other client ClientSettings.IncomingRate (256000 bits) at 30 Hz, so frames
// of 1066 bytes. Some objects of the campaign do not fit in one: they are never sent, nor anything
// that refers to them, and the guest waits for them forever. A guest asks for frames of
// NetworkSettings.MaxServerFrameSize (4096) bytes, as the host's own client gets.
const int kOutgoingBytes = 0x58;     // in the client's network object: uint32, bytes per second
const int kIncomingBytes = 0x5C;     // uint32, bytes per second
const int kOutgoingFrequency = 0x60;  // float, Hz
const int kIncomingFrequency = 0x64;  // float, Hz
const uintptr_t kNetworkSettings = 0x1429333A0;  // pointer to the NetworkSettings in use
const int kMaxClientFrameSize = 0x34;            // uint32, bytes
const int kMaxServerFrameSize = 0x38;            // uint32, bytes
const int kMaxPacket = 0x642;    // payload room in a queued memory packet

// A socket address as the engine stores it: sockaddr bytes followed by their length.
struct Address {
    uint8_t bytes[0x40];
    uint8_t length;
};

struct MemorySocket {
    void** methods;
    void* manager;
    Address local;  // the address it is bound to
    int port;       // the bound port, host byte order
    Address peer;   // where send() goes; receive() sets it to the sender of the packet it returns
};

typedef void* (*DestroyFn)(MemorySocket*, unsigned flags);
typedef bool (*SendFn)(MemorySocket*, const void* data, int size, int extra);
typedef int (*ReceiveFn)(MemorySocket*, void* buffer, int capacity, int* extra);
// mode 0 and 2: memory sockets. mode 1: sockets of the online service, made by `factory`.
typedef bool (*SetupFn)(void* self, int mode, void* factory, int arg4, bool arg5);

struct Kept {
    int size;
    SYSTEMTIME when;
    uint8_t data[kMaxPacket];
};

static Kept g_kept[6];  // the last packets received from the network, oldest overwritten first
static int g_kept_count = 0;

static void keep_packet(const void* data, int size) {
    Kept& kept = g_kept[g_kept_count++ % (int)(sizeof g_kept / sizeof g_kept[0])];
    kept.size = size;
    GetLocalTime(&kept.when);
    memcpy(kept.data, data, size);
}

static void log_kept_packets() {
    const int room = sizeof g_kept / sizeof g_kept[0];
    for (int i = g_kept_count > room ? g_kept_count - room : 0; i < g_kept_count; i++) {
        const Kept& kept = g_kept[i % room];
        log_line("  received at %02d:%02d:%02d.%03d, %d bytes:", kept.when.wHour, kept.when.wMinute, kept.when.wSecond,
                 kept.when.wMilliseconds, kept.size);
        for (int at = 0; at < kept.size; at += 32) {
            char hex[3 * 32 + 1];
            int shown = kept.size - at < 32 ? kept.size - at : 32;
            for (int k = 0; k < shown; k++) snprintf(hex + 3 * k, 4, "%02x ", kept.data[at + k]);
            log_line("    %04x: %s", at, hex);
        }
    }
}

// A disconnect notice is `80 00 x0 e`, then the reason (a SecureReason) in the next 8 bits.
static bool is_disconnect(const void* data, int size) {
    const uint8_t* bytes = (const uint8_t*)data;
    return size >= 5 && size <= 16 && bytes[0] == 0x80 && bytes[1] == 0 && (bytes[2] & 0x0F) == 0 &&
           (bytes[3] & 0xF0) == 0xE0;
}

static int disconnect_reason(const void* data) {
    const uint8_t* bytes = (const uint8_t*)data;
    return (bytes[3] & 0x0F) << 4 | bytes[4] >> 4;
}
bool g_joined = false;  // this client was pointed at a server on another machine
int g_port = kDefaultPort;
static DestroyFn g_destroy = nullptr;
static SendFn g_send = nullptr;
static ReceiveFn g_receive = nullptr;
static SetupFn g_setup = nullptr;

bool g_winsock = false;
Twin g_twins[16];
int g_twin_count = 0;
static int g_failed_port = 0;  // a port whose twin could not be opened: not retried on every frame
static int g_oversized = 0;    // datagrams dropped because they were too big for a memory socket
static int g_traced_in = 0, g_traced_out = 0, g_traced_local = 0;
int g_bad_reads = 0;
static bool g_leaving = false;  // the last packet sent was a disconnect: its repeats are not explained again

static int bound_port(const MemorySocket* socket) {
    return socket->local.length == sizeof(sockaddr_in) ? socket->port : 0;
}

// An address on another machine, or this machine's address on its network. Loopback stays in memory.
static bool is_remote(const Address& address) {
    if (address.length != sizeof(sockaddr_in)) return false;
    sockaddr_in in;
    memcpy(&in, address.bytes, sizeof in);
    uint32_t ip = ntohl(in.sin_addr.s_addr);
    return in.sin_family == AF_INET && in.sin_port != 0 && ip != 0 && ip != 0xFFFFFFFF && (ip >> 24) != 127;
}

// Call with g_lock held.
SOCKET find_twin(int port) {
    for (int i = 0; i < g_twin_count; i++)
        if (g_twins[i].port == port) return g_twins[i].udp;
    return INVALID_SOCKET;
}

// Call with g_lock held. Returns INVALID_SOCKET when the port cannot be opened.
static SOCKET open_twin(int port) {
    SOCKET udp = find_twin(port);
    if (udp != INVALID_SOCKET || port == g_failed_port || port < 1 || port > 65535) return udp;
    g_failed_port = port;
    if (g_twin_count == (int)(sizeof g_twins / sizeof g_twins[0])) {
        log_line("too many sockets open: UDP port %d not opened", port);
        return INVALID_SOCKET;
    }
    if (!g_winsock) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            log_line("WSAStartup failed: %d", WSAGetLastError());
            return INVALID_SOCKET;
        }
        g_winsock = true;
    }
    udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp == INVALID_SOCKET) {
        log_line("socket failed: %d", WSAGetLastError());
        return INVALID_SOCKET;
    }
    sockaddr_in any = {};
    any.sin_family = AF_INET;
    any.sin_port = htons((u_short)port);
    u_long nonblocking = 1;
    if (bind(udp, (sockaddr*)&any, sizeof any) != 0 || ioctlsocket(udp, FIONBIO, &nonblocking) != 0) {
        log_line("cannot open UDP port %d: %d", port, WSAGetLastError());
        closesocket(udp);
        return INVALID_SOCKET;
    }
    g_failed_port = 0;
    g_twins[g_twin_count++] = {port, udp, 0, 0, 0, 0, 0, 0};
    log_line("UDP port %d open", port);
    return udp;
}

// Call with g_lock held.
static void close_twin(int port) {
    for (int i = 0; i < g_twin_count; i++) {
        if (g_twins[i].port != port) continue;
        closesocket(g_twins[i].udp);
        g_twins[i] = g_twins[--g_twin_count];
        log_line("UDP port %d closed", port);
        return;
    }
}

// Call in a guest before it reads or writes a packet of the host's.
// Call in a guest with its client network object, before it connects.
static void ask_for_full_frames(void* client) {
    const char* network = *(const char**)kNetworkSettings;
    if (!network) return;
    struct Rate {
        int bytes, frequency, frame_size;
        const char* what;
    } rates[] = {{kIncomingBytes, kIncomingFrequency, kMaxServerFrameSize, "incoming"},
                 {kOutgoingBytes, kOutgoingFrequency, kMaxClientFrameSize, "outgoing"}};
    for (const Rate& rate : rates) {
        uint32_t* bytes = (uint32_t*)((char*)client + rate.bytes);
        float frequency = *(float*)((char*)client + rate.frequency);
        uint32_t frame = *(const uint32_t*)(network + rate.frame_size);
        if (frequency <= 0 || frequency > 1000 || frame == 0 || frame > 65536) continue;
        uint32_t wanted = (uint32_t)(frame * frequency);
        if (*bytes >= wanted) continue;
        log_line("%s rate raised from %u to %u bytes per second (frames of %u bytes at %.0f Hz)", rate.what, *bytes, wanted,
                 frame, frequency);
        *bytes = wanted;
    }
}

// The host's server sets the byte from its isSinglePlayer (the ServerPeer constructor's first option,
// 0x143B5CBD2 → 0x143B605D9 → 0x14303D420): a server that is not single player (ANCHOR_SPAWN_FLAGS
// =24=0) speaks the compact encoding, and a guest of it keeps its own (ANCHOR_ENCODING=compact).
static bool g_compact_encoding = false;

static void use_host_encoding() {
    uint8_t* plain = (uint8_t*)kPlainEncoding;
    if (!g_joined || *plain == 1 || g_compact_encoding) return;
    *plain = 1;
    log_line("using the host's packet encoding");
}

// Host: when each remote client was last heard from, so that a guest whose game crashed or was
// killed (it sends no disconnect, and the campaign's server waits hours) can be noticed.
struct Peer {
    uint32_t ip;
    uint16_t port;  // network byte order, as in sockaddr_in
    ULONGLONG last;
};
static Peer g_peers[16];
static int g_peer_count = 0;

// Call with g_lock held.
static void heard_from(const sockaddr_in& from) {
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_peer_count; i++) {
        if (g_peers[i].ip == from.sin_addr.s_addr && g_peers[i].port == from.sin_port) {
            g_peers[i].last = now;
            return;
        }
    }
    if (g_peer_count < (int)(sizeof g_peers / sizeof g_peers[0])) {
        g_peers[g_peer_count++] = {from.sin_addr.s_addr, from.sin_port, now};
        return;
    }
    int oldest = 0;
    for (int i = 1; i < g_peer_count; i++)
        if (g_peers[i].last < g_peers[oldest].last) oldest = i;
    g_peers[oldest] = {from.sin_addr.s_addr, from.sin_port, now};
}

// Milliseconds since a packet came from that address; 0 when it never did.
ULONGLONG silent_for(const sockaddr_in& who) {
    EnterCriticalSection(&g_lock);
    ULONGLONG result = 0;
    for (int i = 0; i < g_peer_count; i++)
        if (g_peers[i].ip == who.sin_addr.s_addr && g_peers[i].port == who.sin_port) result = GetTickCount64() - g_peers[i].last;
    LeaveCriticalSection(&g_lock);
    return result;
}

// The next datagram on a twin socket that opens with the players' key (see secure.cpp), or
// kNothingToRead. The ones that do not open are dropped on the way.
static int read_twin(SOCKET udp, char* packet, int capacity, sockaddr_in& from) {
    for (int dropped = 0; dropped < 64; dropped++) {
        int got = receive_opened(udp, packet, capacity, from);
        if (got != kRefused) return got;
    }
    return kNothingToRead;
}

static int receive_hook(MemorySocket* socket, void* buffer, int capacity, int* extra) {
    if (!g_host) unblock_guest();
    int size = g_receive(socket, buffer, capacity, extra);
    int port = bound_port(socket);
    if (size != -1) {
        if (g_trace && port == g_port && g_traced_local < g_trace) {
            EnterCriticalSection(&g_lock);
            g_traced_local++;
            log_packet("local ->", *(const sockaddr_in*)socket->peer.bytes, buffer, size);
            LeaveCriticalSection(&g_lock);
        }
        return size;
    }
    if (!port) return -1;

    EnterCriticalSection(&g_lock);
    int result = -1;
    SOCKET udp = g_host && port == g_port ? open_twin(port) : find_twin(port);
    if (udp != INVALID_SOCKET) {
        static char packet[4096];  // more than a sealed datagram holds (g_lock held)
        sockaddr_in from = {};
        int got = read_twin(udp, packet, sizeof packet, from);
        // The DLLs' own datagrams are taken out here; the game gets the next one.
        for (int skipped = 0; got > 0 && got <= kMaxPacket && skipped < 64 && side_datagram(udp, packet, got, from); skipped++) {
            if (g_host && packet[8] != kHello) heard_from(from);
            got = read_twin(udp, packet, sizeof packet, from);
        }
        // An empty or oversized datagram cannot be a packet of the game: drop it.
        if (got > kMaxPacket) {
            if (g_oversized++ < 5) log_line("dropped a datagram of %d bytes on UDP port %d (more than %d)", got, port, kMaxPacket);
        } else if (got > 0 && side_datagram(udp, packet, got, from)) {
            if (g_host && packet[8] != kHello) heard_from(from);
        } else if (got > 0) {
            memcpy(buffer, packet, got);
            memset(socket->peer.bytes, 0, sizeof(sockaddr_in));
            memcpy(socket->peer.bytes, &from, sizeof from);
            socket->peer.length = sizeof from;
            if (extra) *extra = 0;
            use_host_encoding();
            if (g_host) heard_from(from);
            for (int i = 0; i < g_twin_count; i++)
                if (g_twins[i].udp == udp) g_twins[i].received++;
            if (g_trace) keep_packet(packet, got);
            if (g_traced_in < g_trace || (g_trace && is_disconnect(packet, got))) {
                g_traced_in++;
                log_packet("remote ->", from, packet, got);
            }
            if (!g_host) {
                ask_character(udp, from);
                ask_face(udp, from);
                offer_my_character(udp, from);
                send_screen_state(udp, from);
                ask_backpack(udp, from);
                ask_fog(udp, from);
                mirror_ask(udp, from, g_journal_mirror);
                mirror_ask(udp, from, g_pins_mirror);
                mirror_ask(udp, from, g_dynamic_pins_mirror);
            } else {
                pull_guest_faces(udp);
            }
            result = got;
        }
    }
    LeaveCriticalSection(&g_lock);
    return result;
}

static bool send_hook(MemorySocket* socket, const void* data, int size, int extra) {
    int port = bound_port(socket);
    if (!port || !is_remote(socket->peer)) return g_send(socket, data, size, extra);
    sockaddr_in to;
    memcpy(&to, socket->peer.bytes, sizeof to);
    EnterCriticalSection(&g_lock);
    use_host_encoding();
    SOCKET udp = open_twin(port);
    bool sent = udp != INVALID_SOCKET && send_sealed(udp, data, size, to) == size;
    for (int i = 0; sent && i < g_twin_count; i++)
        if (g_twins[i].udp == udp) {
            Twin& twin = g_twins[i];
            twin.sent++;
            unsigned wire = (unsigned)(size + kSealOverhead);
            if (wire > twin.largest) twin.largest = wire;
            if (wire > kOneFrame) twin.fragmented++;
        }
    bool leaving = g_trace && is_disconnect(data, size);
    if (g_traced_out < g_trace || leaving) {
        g_traced_out++;
        log_packet(sent ? "-> remote" : "NOT SENT -> remote", to, data, size);
    }
    if (leaving && !g_leaving) {
        log_line("this side disconnects, reason %d. Last packets received:", disconnect_reason(data));
        log_kept_packets();
        log_line("  possible return addresses on the stack, innermost first:");
        log_stack();
    }
    g_leaving = leaving;
    LeaveCriticalSection(&g_lock);
    return sent;
}

static void* destroy_hook(MemorySocket* socket, unsigned flags) {
    int port = bound_port(socket);
    if (port) {
        EnterCriticalSection(&g_lock);
        close_twin(port);
        LeaveCriticalSection(&g_lock);
    }
    return g_destroy(socket, flags);
}

static bool setup_hook(void* self, int mode, void* factory, int arg4, bool arg5) {
    log_line("client connection setup: mode %d, factory %p, %d, %d, called from %p", mode, factory, arg4, (int)arg5,
             __builtin_return_address(0));
    if (mode == 1 && !g_host) {
        // With -Client.ServerIp the game asks for the online service's sockets, which only work
        // inside a session of that service. A direct connection uses memory sockets, which this
        // DLL joins to UDP. The host keeps what the game chose.
        log_line("client connection setup: using memory sockets instead of the online service's");
        mode = 0;
        g_joined = true;
        use_host_encoding();
        ask_for_full_frames(self);
    }
    return g_setup(self, mode, factory, arg4, arg5);
}

// Setup: the memory sockets' hooks and the client connection's setup. The originals are stored before
// the table entries change, so a hook never runs without one. False when a table cannot be changed.
bool install_sockets() {
    char encoding[16] = "";
    g_compact_encoding = GetEnvironmentVariableA("ANCHOR_ENCODING", encoding, sizeof encoding) && strcmp(encoding, "compact") == 0;
    g_destroy = (DestroyFn)kMemorySocketDestroy;
    g_send = (SendFn)kMemorySocketSend;
    g_receive = (ReceiveFn)kMemorySocketReceive;
    g_setup = (SetupFn)kClientNetSetup;
    return replace_method(kMemorySocketMethods, kDestroySlot, (void*)destroy_hook) &&
           replace_method(kMemorySocketMethods, kSendSlot, (void*)send_hook) &&
           replace_method(kMemorySocketMethods, kReceiveSlot, (void*)receive_hook) &&
           replace_method(kClientNetMethods, kSetupSlot, (void*)setup_hook);
}

}  // namespace anchor
