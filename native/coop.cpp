// Anchor: the in-game part, loaded by the game as dinput8.dll.
//
// The campaign runs a server and a client in one process. They talk through "memory sockets":
// an in-process stand-in for UDP, where a packet is queued under its destination port. This DLL
// gives a memory socket a real UDP socket on the same port number (its "twin"), so that the
// campaign server can be reached from another machine and a client can reach a server on one:
//   - a packet sent to an address that is not this machine's loopback leaves through the twin;
//   - when a memory socket has nothing queued, it receives from its twin.
//
// It is loaded in place of dinput8.dll (WINEDLLOVERRIDES=dinput8=n,b under Proton) and changes no
// game code: it only replaces entries in method tables.
//
// Settings come from the environment:
//   ANCHOR=host[:port]   also open the twin of the server socket (default port 25200) at once,
//                          so that the server hears clients it has never sent anything to
//   ANCHOR=join          the above rules, and a client started with -Client.ServerIp <address>
//                          connects through memory sockets (so through UDP) to that address, with
//                          the host's packet encoding and the host's frame size (see below)
//   ANCHOR_TRACE=n       diagnostics: log the first n packets of each direction as hex; when this
//                          side sends a disconnect, the last packets it received and the call stack;
//                          packets the game cannot read to their end, and which part failed; and
//                          every 10 seconds, datagrams per UDP port and the fate of ghost packets
// Without ANCHOR the DLL only forwards DirectInput.

#include <winsock2.h>
#include <windows.h>
#include <utility>
#include <shlobj.h>

#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

// --- The game build this was made for: patch 11, build 922724. The image is never relocated. ---

const uintptr_t kImageBase = 0x140000000;
const uint32_t kImageTimestamp = 0x55D7832F;
const uint32_t kImageSize = 0x64AB000;

const uintptr_t kMemorySocketMethods = 0x141DA0100;  // method table of the memory socket
const uintptr_t kMemorySocketSend = 0x143053F0A;     // entry 1
const uintptr_t kMemorySocketReceive = 0x143053BBC;  // entry 2
const uintptr_t kMemorySocketDestroy = 0x14304FFF2;  // entry 0
const int kDestroySlot = 0;
const int kSendSlot = 1;
const int kReceiveSlot = 2;

const uintptr_t kClientNetMethods = 0x141DB54D0;  // method table of the client's connection setup object
const uintptr_t kClientNetSetup = 0x1430EAB4C;    // entry 15
const uintptr_t kClientNetLost = 0x1430EC4F0;     // entry 5: the network layer reports that the connection ended
const int kSetupSlot = 15;
const int kLostSlot = 5;

// A connection reads each packet through its stream managers (messages, ghosts, moves...).
const uintptr_t kStreamSetMethods = 0x142001C20;  // method table of a connection's set of stream managers
const uintptr_t kStreamSetRead = 0x143C7DB3E;     // entry 1: read one packet
const int kReadSlot = 1;
const uintptr_t kReadBits = 0x14304151B;  // unsigned(stream, count)
const uintptr_t kSkipBits = 0x143041E4A;  // bool(stream, count)

const uintptr_t kGhostManagerMethods = 0x142000D50;  // the stream manager that carries ghosts
const uintptr_t kGhostManagerRead = 0x143C6F3BF;     // entry 1
const uintptr_t kGhostManagerWrite = 0x143C70F5A;    // entry 3: int(manager, stream, ...)
const int kGhostWriteSlot = 3;
// entry 2: void(manager, fate, record of a sent packet). Fate 1: delivered, so the ghosts it
// introduced are established. 0: lost, so what it carried is sent again. 2: only forgotten.
const uintptr_t kGhostManagerFate = 0x143C6D91A;
const int kGhostFateSlot = 2;
const uintptr_t kReadBool = 0x14303FB77;             // bool(stream)
const uintptr_t kReadFloat = 0x14304152B;            // float(stream)
const uintptr_t kGhostRemove = 0x143C6F92A;          // bool(manager, stream): reads one "ghost is gone" entry
const uintptr_t kGhostUpdate = 0x143C6F9FA;          // bool(manager, stream): reads one new or changed ghost
const uintptr_t kGhostFactoryMethods = 0x141E665F0;  // the client's maker of ghosts (replicated objects)
const uintptr_t kGhostFactoryCreate = 0x1439FC5E6;   // entry 0: void*(self, stream, ghost id)
const uintptr_t kGhostClassBits = 0x142A6E1C0;       // int: bits of a ghost class number in a packet
const uintptr_t kGhostClasses = 0x142A6E1C8;         // pointer to {begin, end} of {name, create} pairs

const uintptr_t kCodeStart = 0x142ECE000;  // the game's code, as decrypted in memory
const uintptr_t kCodeEnd = 0x144BCE000;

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

const int kDefaultPort = 25200;  // NetworkSettings.ServerPort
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
struct Text {
    const char* begin;
    const char* end;
};
typedef void (*LostFn)(void* self, int reason, const Text* text);

// --- Log ---

CRITICAL_SECTION g_lock;
HANDLE g_log = INVALID_HANDLE_VALUE;

void log_line(const char* format, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    char line[1200];
    SYSTEMTIME now;
    GetLocalTime(&now);
    int used = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_list args;
    va_start(args, format);
    int more = vsnprintf(line + used, sizeof line - used - 2, format, args);
    va_end(args);
    if (more < 0) return;
    used += more < (int)sizeof line - used - 2 ? more : (int)sizeof line - used - 3;
    line[used++] = '\r';
    line[used++] = '\n';
    DWORD written;
    WriteFile(g_log, line, used, &written, nullptr);
}

void log_packet(const char* what, const sockaddr_in& who, const void* data, int size) {
    char hex[3 * 96 + 1];
    int shown = size < 96 ? size : 96;
    for (int i = 0; i < shown; i++) snprintf(hex + 3 * i, 4, "%02x ", ((const uint8_t*)data)[i]);
    hex[3 * shown] = 0;
    const uint8_t* ip = (const uint8_t*)&who.sin_addr;
    log_line("%s %d.%d.%d.%d:%d %d bytes: %s%s", what, ip[0], ip[1], ip[2], ip[3], ntohs(who.sin_port), size, hex,
             shown < size ? "..." : "");
}

// --- Aids for finding why a connection drops (only with ANCHOR_TRACE) ---

struct Kept {
    int size;
    SYSTEMTIME when;
    uint8_t data[kMaxPacket];
};

Kept g_kept[6];  // the last packets received from the network, oldest overwritten first
int g_kept_count = 0;

void keep_packet(const void* data, int size) {
    Kept& kept = g_kept[g_kept_count++ % (int)(sizeof g_kept / sizeof g_kept[0])];
    kept.size = size;
    GetLocalTime(&kept.when);
    memcpy(kept.data, data, size);
}

void log_kept_packets() {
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

// True when the bytes before `address` are a call instruction, so `address` can be a return address.
bool follows_call(uintptr_t address) {
    const uint8_t* code = (const uint8_t*)address;
    if (code[-5] == 0xE8) return true;                              // call rel32
    for (int length = 2; length <= 7; length++)                     // call through a register or memory
        if (code[-length] == 0xFF && (code[1 - length] & 0x38) == 0x10) return true;
    return false;
}

// The game's functions cannot be unwound reliably (the copy protection leaves some without unwind
// data), so this lists every value on the stack that can be a return address into the game's code.
// Some are leftovers of earlier calls.
void log_stack() {
    const uintptr_t* top = (const uintptr_t*)((NT_TIB*)NtCurrentTeb())->StackBase;
    const uintptr_t* slot = (const uintptr_t*)__builtin_frame_address(0);
    char line[1000];
    int used = 0, found = 0;
    for (; slot < top && found < 160; slot++) {
        if (*slot < kCodeStart + 8 || *slot >= kCodeEnd || !follows_call(*slot)) continue;
        used += snprintf(line + used, sizeof line - used, "%llx ", (unsigned long long)*slot);
        if (++found % 8 == 0) {
            log_line("    %s", line);
            used = 0;
        }
    }
    if (used) log_line("    %s", line);
}

// A disconnect notice is `80 00 x0 e`, then the reason (a SecureReason) in the next 8 bits.
bool is_disconnect(const void* data, int size) {
    const uint8_t* bytes = (const uint8_t*)data;
    return size >= 5 && size <= 16 && bytes[0] == 0x80 && bytes[1] == 0 && (bytes[2] & 0x0F) == 0 &&
           (bytes[3] & 0xF0) == 0xE0;
}

int disconnect_reason(const void* data) {
    const uint8_t* bytes = (const uint8_t*)data;
    return (bytes[3] & 0x0F) << 4 | bytes[4] >> 4;
}

// --- UDP twins of memory sockets ---

struct Twin {
    int port;
    SOCKET udp;
    unsigned sent, received;  // datagrams
    unsigned reported_sent, reported_received;
};

extern HMODULE g_self;
bool g_host = false;
bool g_joined = false;  // this client was pointed at a server on another machine
int g_port = kDefaultPort;
int g_trace = 0;
DestroyFn g_destroy = nullptr;
SendFn g_send = nullptr;
ReceiveFn g_receive = nullptr;
SetupFn g_setup = nullptr;
LostFn g_lost = nullptr;

bool g_winsock = false;
Twin g_twins[16];
int g_twin_count = 0;
int g_failed_port = 0;  // a port whose twin could not be opened: not retried on every frame
int g_oversized = 0;    // datagrams dropped because they were too big for a memory socket
int g_traced_in = 0, g_traced_out = 0, g_traced_local = 0;
int g_bad_reads = 0;
bool g_watch_ghost_reads = false;  // the ghost stream manager is the one read_ghosts() was written for
bool g_leaving = false;  // the last packet sent was a disconnect: its repeats are not explained again

int bound_port(const MemorySocket* socket) {
    return socket->local.length == sizeof(sockaddr_in) ? socket->port : 0;
}

// An address on another machine, or this machine's address on its network. Loopback stays in memory.
bool is_remote(const Address& address) {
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
SOCKET open_twin(int port) {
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
    g_twins[g_twin_count++] = {port, udp, 0, 0, 0, 0};
    log_line("UDP port %d open", port);
    return udp;
}

// Call with g_lock held.
void close_twin(int port) {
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
void ask_for_full_frames(void* client) {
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
bool g_compact_encoding = false;

void use_host_encoding() {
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
Peer g_peers[16];
int g_peer_count = 0;

// Call with g_lock held.
void heard_from(const sockaddr_in& from) {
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

// --- Side channel between the two DLLs ---
// Datagrams of the DLLs' own travel on the game's UDP sockets, marked so that the receiving DLL takes
// them out before the game sees them (a game packet starts with a packed header, never with this).
const char kSideMagic[8] = {'D', 'A', 'I', 'C', 'O', 'O', 'P', 1};  // the last byte is the version
enum SideKind : uint8_t {
    // The host's save character, for the guests' games to draw it.
    kAskCharacter = 1,  // guest -> host
    kCharacter = 2,     // host -> guest: CustomCharacter
    kAskFace = 3,       // guest -> host: u32 first piece wanted
    kFace = 4,          // host -> guest: pieces of the face
    // A guest's own character, made with the character creator in its game.
    kOfferCharacter = 5,  // guest -> host: guest ID, CustomCharacter, u32 face size
    kAskGuestFace = 6,    // host -> guest: u32 first piece wanted, or kNothingMissing once it has it all
    kGuestFace = 7,       // guest -> host: pieces of the face
    // Before a guest connects, from a socket of its own: which campaign the host plays.
    kHello = 8,    // guest -> host: guest ID
    kWelcome = 9,  // host -> guest: Welcome
    // Which party slots wear a guest's own character, and with which face.
    kWears = 10,   // host -> guest: Wears
    // A guest's own character's build (equipment, abilities, stats), after its face.
    kAskGuestBuild = 11,  // host -> guest: u32 first piece wanted
    kGuestBuild = 12,     // guest -> host: pieces of the build
    // Whether a guest's HUD shows (it has no full screen open, so no Character Record or Inventory).
    kScreenState = 13,    // guest -> host: u8 1 = the HUD shows
    // The party's backpack, as the host's server keeps it (see build_backpack).
    kAskBackpack = 14,  // guest -> host: u32 version it has, u32 version it is receiving, u32 first piece it misses
    kBackpack = 15,     // host -> guest: u32 version, u32 total size, u32 offset, u32 length, then the bytes
    // A map's fog of war, as the host's server keeps it (see the map's fog below).
    kAskFog = 16,  // guest -> host: u32 map id, u32 request, u32 first piece it misses
    kFog = 17,     // host -> guest: u32 map id, u32 request, u32 flag, u32 total size, u32 offset, u32 length, bytes
    // The journal entries' states (see the journal below), as a Mirror.
    kAskJournal = 18,  // guest -> host: as kAskBackpack
    kJournal = 19,     // host -> guest: as kBackpack
    // The map pins' states on the client (see the map's pins below), as a Mirror.
    kAskPins = 20,  // guest -> host: as kAskBackpack
    kPins = 21,     // host -> guest: as kBackpack
    // The map's dynamic pins (quest objectives and the like; see the map's dynamic pins below), as a Mirror.
    kAskDynamicPins = 22,  // guest -> host: as kAskBackpack
    kDynamicPins = 23,     // host -> guest: as kBackpack
};

// A custom character as the character creator made it: what CharacterCreationResponsePlayerCharacter-
// DataMessage carries (race, gender, class and the like, the name). The client's character-creation
// holder keeps the same values from +0x08 (values), +0x20 (name) and +0x28 (more).
struct CustomCharacter {
    uint32_t values[6];  // message +0x28..+0x3C: class, subclass, background, gender, race, voice
    uint32_t more[7];    // message +0x48..+0x60: difficulty, the four words of the character's ID, ?, height
    char name[64];       // message +0x40
};
const int kHolderValues = 0x08, kHolderName = 0x20, kHolderMore = 0x28;
CustomCharacter g_character;     // host: its save's character; guest: the host's, once it came
bool g_have_character = false;
sockaddr_in g_sent_character[16];  // host: the guests' addresses it sent its character to
int g_sent_character_count = 0;
ULONGLONG g_character_asked = 0;  // guest: when it last asked

// The character creator gives each new character an ID of four random words: it names the files.
void character_id(const CustomCharacter& character, char* text) {
    snprintf(text, 33, "%08X%08X%08X%08X", character.more[1], character.more[2], character.more[3], character.more[4]);
}

bool same_character(const CustomCharacter& a, const CustomCharacter& b) {
    return memcmp(a.more + 1, b.more + 1, 4 * sizeof a.more[0]) == 0;
}

// The character's face. The character creator's result is one record per custom head in the client's
// character-creation holder (+0x48: vector of 0xE8-byte records), read from the save on the host's
// client. Record: +0x00 vector shader parameters (0x20 each), +0x20 texture shader parameters (8 each),
// +0x40 body shader handles (4 each), +0x60 six index bytes (head override, gender, race, hair, beard,
// horns) and two spare, +0x68 head variations (vectors of face vertex bytes, 0x20 each), +0x88 bone
// offsets (0x10 each), +0xA8 bone name hashes (4 each), +0xC8 the creator's DNA (bytes). Every vector
// is {begin, end, capacity, allocator}. The sending DLL flattens the record into a blob and sends it in
// pieces; the receiving DLL rebuilds the record (see install_face).
struct GameVector {
    char* begin;
    char* end;
    char* capacity;
    void* arena;
};
const int kFaceRecord = 0xE8;
const int kFaceArrays[] = {0x00, 0x20, 0x40, 0x88, 0xA8, 0xC8};  // the plain arrays, in blob order
const int kFaceHeads = 0x68;
const int kFaceIndexBytes = 0x60;
const uint32_t kFaceChunk = 1200;
const uint32_t kFaceMax = 1 << 20;
const uint32_t kFacePieces = (kFaceMax + kFaceChunk - 1) / kFaceChunk;
const uint32_t kNothingMissing = 0xFFFFFFFF;

// A flattened face on either end of a transfer.
struct Blob {
    char* data;
    uint32_t size;  // 0 with ready set: there is no face
    bool ready;     // sender: flattened; receiver: complete
    ULONGLONG asked;
    uint8_t pieces[kFacePieces];  // receiver: which pieces came
};

char* g_holder = nullptr;  // this client's character-creation holder
Blob g_face;               // host: its flattened face; guest: the host's, being received

// The blob is {u32 version, 8 index bytes, u32 size of each plain array, u32 head count, u32 size of
// each head}, then the bytes in that order. False when it would be too large.
bool flatten_record(const char* record, Blob& blob) {
    const GameVector* heads = (const GameVector*)(record + kFaceHeads);
    uint32_t head_count = (uint32_t)((heads->end - heads->begin) / sizeof(GameVector));
    uint32_t size = 4 + 8 + 4 * 6 + 4 + 4 * head_count;
    for (int offset : kFaceArrays) size += (uint32_t)(((const GameVector*)(record + offset))->end - ((const GameVector*)(record + offset))->begin);
    for (uint32_t i = 0; i < head_count; i++) size += (uint32_t)(((GameVector*)heads->begin)[i].end - ((GameVector*)heads->begin)[i].begin);
    char* data = size <= kFaceMax ? (char*)malloc(size) : nullptr;
    if (!data) return false;
    char* out = data;
    auto put = [&](const void* bytes, uint32_t length) { memcpy(out, bytes, length); out += length; };
    uint32_t version = 1;
    put(&version, 4);
    put(record + kFaceIndexBytes, 8);
    for (int offset : kFaceArrays) {
        uint32_t length = (uint32_t)(((const GameVector*)(record + offset))->end - ((const GameVector*)(record + offset))->begin);
        put(&length, 4);
    }
    put(&head_count, 4);
    for (uint32_t i = 0; i < head_count; i++) {
        uint32_t length = (uint32_t)(((GameVector*)heads->begin)[i].end - ((GameVector*)heads->begin)[i].begin);
        put(&length, 4);
    }
    for (int offset : kFaceArrays) {
        const GameVector* array = (const GameVector*)(record + offset);
        put(array->begin, (uint32_t)(array->end - array->begin));
    }
    for (uint32_t i = 0; i < head_count; i++) {
        GameVector& head = ((GameVector*)heads->begin)[i];
        put(head.begin, (uint32_t)(head.end - head.begin));
    }
    free(blob.data);
    blob.data = data;
    blob.size = size;
    blob.ready = true;
    return true;
}

// Host: flattens its save character's face once. Call with g_lock held.
void flatten_face() {
    if (g_face.ready) return;
    g_face.ready = true;
    GameVector* records = g_holder ? (GameVector*)(g_holder + 0x48) : nullptr;
    if (!records || records->end - records->begin < kFaceRecord) {
        log_line("the save's character has no face record to send");
        return;
    }
    if (!flatten_record(records->begin, g_face)) {
        log_line("the save's character's face is too large to send");
        return;
    }
    log_line("the save's character's face: %u bytes", g_face.size);
}

// Up to 8 pieces from the one the other side asks for.
void send_pieces(SOCKET udp, const sockaddr_in& to, SideKind kind, const Blob& blob, uint32_t first) {
    char datagram[9 + 12 + kFaceChunk];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kind;
    uint32_t pieces = (blob.size + kFaceChunk - 1) / kFaceChunk;
    for (uint32_t piece = first; piece < first + 8 && (piece < pieces || (pieces == 0 && piece == 0)); piece++) {
        uint32_t offset = piece * kFaceChunk;
        uint32_t length = blob.size - offset < kFaceChunk ? blob.size - offset : kFaceChunk;
        memcpy(datagram + 9, &blob.size, 4);
        memcpy(datagram + 13, &offset, 4);
        memcpy(datagram + 17, &length, 4);
        if (length) memcpy(datagram + 21, blob.data + offset, length);
        sendto(udp, datagram, 21 + length, 0, (const sockaddr*)&to, sizeof to);
    }
}

// One piece of the other side's face. True when it completed the blob.
bool receive_piece(Blob& blob, const char* data, int size) {
    if (blob.ready || size < 12) return false;
    uint32_t total, offset, length;
    memcpy(&total, data, 4);
    memcpy(&offset, data + 4, 4);
    memcpy(&length, data + 8, 4);
    if (total > kFaceMax || (int)(12 + length) > size || offset + length > total || offset % kFaceChunk) return false;
    if (!blob.data) {
        blob.data = (char*)malloc(total ? total : 1);
        if (!blob.data) return false;
        blob.size = total;
        memset(blob.pieces, 0, sizeof blob.pieces);
    }
    if (total != blob.size) return false;
    memcpy(blob.data + offset, data + 12, length);
    blob.pieces[offset / kFaceChunk] = 1;
    uint32_t pieces = (total + kFaceChunk - 1) / kFaceChunk;
    for (uint32_t i = 0; i < pieces; i++)
        if (!blob.pieces[i]) return false;
    blob.ready = true;
    return true;
}

uint32_t first_missing(const Blob& blob) {
    if (blob.ready) return kNothingMissing;
    if (!blob.data) return 0;
    uint32_t pieces = (blob.size + kFaceChunk - 1) / kFaceChunk, first = 0;
    while (first < pieces && blob.pieces[first]) first++;
    return first;
}

void send_ask(SOCKET udp, const sockaddr_in& to, SideKind kind, uint32_t first) {
    char ask[13];
    memcpy(ask, kSideMagic, 8);
    ask[8] = kind;
    memcpy(ask + 9, &first, 4);
    sendto(udp, ask, sizeof ask, 0, (const sockaddr*)&to, sizeof to);
}

// Asks for the first piece still missing, at most every 30 ms.
void ask_pieces(SOCKET udp, const sockaddr_in& to, SideKind kind, Blob& blob) {
    ULONGLONG now = GetTickCount64();
    if (blob.ready || now < blob.asked + 30) return;
    blob.asked = now;
    send_ask(udp, to, kind, first_missing(blob));
}

// --- Characters kept on disk: <Documents>\BioWare\Dragon Age Inquisition\Co-op ---
// A guest plays a character of its own in each host's campaign; a campaign is named by the ID of the
// host's save character. The guest keeps its character for a campaign in characters\<campaign>.dat, and
// the host keeps each guest's in guests\<campaign>\<guest ID>.dat, the guest ID being a random number
// each guest's game makes once (guest-id). File: "DAICHAR" and a version byte, the CustomCharacter,
// u32 face size, the face blob, and from version 2 on u32 build size and the build (as the party's
// member cache keeps one: see CachedBuild).
const char kCharacterFileMagic[8] = {'D', 'A', 'I', 'C', 'H', 'A', 'R', 2};

// The folder, created when missing, with `name` appended. False when there is no Documents folder.
bool coop_path(const wchar_t* folder, const wchar_t* name, wchar_t* path) {
    if (SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, path) != S_OK) return false;
    const wchar_t* parts[] = {L"\\BioWare\\Dragon Age Inquisition\\Co-op", folder};
    for (const wchar_t* part : parts) {
        if (!part) continue;
        if (wcslen(path) + wcslen(part) + 2 >= MAX_PATH) return false;
        // Each folder on the way, made when missing.
        for (const wchar_t* at = part; *at; at++) {
            if (*at == L'\\' && at != part) CreateDirectoryW(path, nullptr);
            size_t length = wcslen(path);
            path[length] = *at;
            path[length + 1] = 0;
        }
        CreateDirectoryW(path, nullptr);
    }
    if (wcslen(path) + wcslen(name) + 2 >= MAX_PATH) return false;
    wcscat(path, L"\\");
    wcscat(path, name);
    return true;
}

// A file next to the DLL.
void beside_dll(const wchar_t* name, wchar_t* path) {
    DWORD length = GetModuleFileNameW(g_self, path, MAX_PATH);
    while (length && path[length - 1] != L'\\' && path[length - 1] != L'/') length--;
    path[length] = 0;
    if (length + wcslen(name) + 1 < MAX_PATH) wcscat(path, name);
}

void write_whole(const wchar_t* path, const void* data, uint32_t size) {
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(file, data, size, &written, nullptr);
    CloseHandle(file);
}

bool write_character(const wchar_t* path, const CustomCharacter& character, const Blob& face, const Blob& build) {
    wchar_t temporary[MAX_PATH + 8];
    swprintf(temporary, MAX_PATH + 8, L"%ls.new", path);
    HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written;
    bool ok = WriteFile(file, kCharacterFileMagic, 8, &written, nullptr) &&
              WriteFile(file, &character, sizeof character, &written, nullptr) &&
              WriteFile(file, &face.size, 4, &written, nullptr) &&
              (!face.size || WriteFile(file, face.data, face.size, &written, nullptr)) &&
              WriteFile(file, &build.size, 4, &written, nullptr) &&
              (!build.size || WriteFile(file, build.data, build.size, &written, nullptr));
    CloseHandle(file);
    // Replaced in one step, so that a crash never leaves half a character.
    if (!ok || !MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temporary);
        return false;
    }
    return true;
}

// A u32 size and that many bytes (at most kFaceMax).
bool read_sized(HANDLE file, Blob& blob) {
    DWORD got;
    uint32_t size = 0;
    if (!ReadFile(file, &size, 4, &got, nullptr) || got != 4 || size > kFaceMax) return false;
    char* data = size ? (char*)malloc(size) : nullptr;
    if (size && (!data || !ReadFile(file, data, size, &got, nullptr) || got != size)) {
        free(data);
        return false;
    }
    free(blob.data);
    blob.data = data;
    blob.size = size;
    blob.ready = true;
    return true;
}

// `build` may be null; a version-1 file has none (size 0).
bool read_character(const wchar_t* path, CustomCharacter& character, Blob& face, Blob* build = nullptr) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char magic[8];
    DWORD got;
    bool ok = ReadFile(file, magic, 8, &got, nullptr) && got == 8 && memcmp(magic, kCharacterFileMagic, 7) == 0 &&
              (magic[7] == 1 || magic[7] == 2) && ReadFile(file, &character, sizeof character, &got, nullptr) &&
              got == sizeof character;
    Blob read_face = {}, read_build = {};
    ok = ok && read_sized(file, read_face);
    if (ok && magic[7] >= 2) ok = read_sized(file, read_build);
    read_build.ready = true;
    CloseHandle(file);
    if (!ok) {
        free(read_face.data);
        free(read_build.data);
        return false;
    }
    character.name[sizeof character.name - 1] = 0;
    free(face.data);
    face = read_face;
    if (build) {
        free(build->data);
        *build = read_build;
    } else {
        free(read_build.data);
    }
    return true;
}

// The party slots (by fixed index) whose characters are guests' own, the head id their face gets on
// every client, and whose character it is.
struct WornFace {
    int32_t index;
    int32_t head_id;
    uint32_t character[4];  // the character's ID
};
struct Wears {
    uint32_t count;
    WornFace faces[4];
};
Wears g_worn = {};  // guest: as the host last told

// The host's answer to a guest's hello.
struct Welcome {
    uint8_t playing;        // the host has a campaign loaded (else the rest is empty)
    uint8_t known;          // the host has a character of this guest's in it
    uint32_t campaign[4];   // ID of the host's save character
    char name[64];          // the name of the guest's character there
};

void hex_words(const uint32_t* words, char* text) {
    snprintf(text, 33, "%08X%08X%08X%08X", words[0], words[1], words[2], words[3]);
}

// --- A guest's own character ---
uint8_t g_guest_id[16];      // guest: made once, kept in guest-id
bool g_have_guest_id = false;
uint32_t g_campaign[4];      // guest: the host's campaign, from its welcome
bool g_have_campaign = false;
CustomCharacter g_mine;      // guest: its character in that campaign
bool g_have_mine = false;
Blob g_my_face;
Blob g_my_build;             // ready, size 0: none
bool g_mine_taken = false;   // the host has all of it
ULONGLONG g_mine_offered = 0;

// Guest: reads its ID, or makes one. Call on the game's main thread, never while the DLL loads.
void load_guest_id() {
    if (g_have_guest_id) return;
    wchar_t path[MAX_PATH];
    if (!coop_path(nullptr, L"guest-id", path)) return;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    char text[33] = "";
    DWORD got = 0;
    if (file != INVALID_HANDLE_VALUE) {
        ReadFile(file, text, 32, &got, nullptr);
        CloseHandle(file);
    }
    bool ok = got == 32;
    for (int i = 0; ok && i < 16; i++) {
        unsigned value;
        ok = sscanf(text + 2 * i, "%2x", &value) == 1;
        g_guest_id[i] = (uint8_t)value;
    }
    if (!ok) {
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        uint64_t seed = (uint64_t)counter.QuadPart ^ ((uint64_t)GetCurrentProcessId() << 32) ^ GetTickCount64();
        for (int i = 0; i < 16; i++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            g_guest_id[i] = (uint8_t)(seed >> 56);
        }
        for (int i = 0; i < 16; i++) snprintf(text + 2 * i, 3, "%02X", g_guest_id[i]);
        file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD written;
            WriteFile(file, text, 32, &written, nullptr);
            CloseHandle(file);
        }
        log_line("made this guest's ID: %s", text);
    }
    g_have_guest_id = true;
}

// Guest: its character in the host's campaign, if it made one. Call with the campaign known.
bool my_character_path(wchar_t* path) {
    char campaign[33];
    hex_words(g_campaign, campaign);
    wchar_t name[48];
    swprintf(name, 48, L"%hs.dat", campaign);
    return coop_path(L"\\characters", name, path);
}

void load_my_character() {
    wchar_t path[MAX_PATH];
    CustomCharacter character;
    Blob face = {}, build = {};
    if (!my_character_path(path) || !read_character(path, character, face, &build)) return;
    EnterCriticalSection(&g_lock);
    g_mine = character;
    free(g_my_face.data);
    g_my_face = face;
    free(g_my_build.data);
    g_my_build = build;
    g_have_mine = true;
    g_mine_taken = false;
    LeaveCriticalSection(&g_lock);
    log_line("your character in this campaign: %s (class %d, gender %d, race %d), face of %u bytes, build of %u bytes", character.name,
             character.values[0], character.values[3], character.values[4], face.size, build.size);
}

// Guest: offers its character to the host once a second, until the host has it. Call with g_lock held.
void offer_my_character(SOCKET udp, const sockaddr_in& host) {
    if (g_host || !g_have_mine || g_mine_taken) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_mine_offered + 1000) return;
    g_mine_offered = now;
    char offer[9 + 16 + sizeof(CustomCharacter) + 8];
    memcpy(offer, kSideMagic, 8);
    offer[8] = kOfferCharacter;
    memcpy(offer + 9, g_guest_id, 16);
    memcpy(offer + 9 + 16, &g_mine, sizeof g_mine);
    memcpy(offer + 9 + 16 + sizeof g_mine, &g_my_face.size, 4);
    memcpy(offer + 9 + 16 + sizeof g_mine + 4, &g_my_build.size, 4);
    sendto(udp, offer, sizeof offer, 0, (const sockaddr*)&host, sizeof host);
}

ULONGLONG g_party_alive_at = 0;  // host: when its server's party manager last updated
ULONGLONG g_server_stopped_at = 0;  // host: when its server was last stopped

// Host: the characters its guests brought.
struct GuestCharacter {
    sockaddr_in from;
    uint8_t guest_id[16];
    CustomCharacter character;
    Blob face;
    Blob build;  // the one this host kept, else the guest's; ready with size 0: none
};
GuestCharacter* g_guest_characters[16];
int g_guest_character_count = 0;

GuestCharacter* guest_character(const sockaddr_in& from) {
    for (int i = 0; i < g_guest_character_count; i++)
        if (g_guest_characters[i]->from.sin_addr.s_addr == from.sin_addr.s_addr && g_guest_characters[i]->from.sin_port == from.sin_port)
            return g_guest_characters[i];
    return nullptr;
}

// Host: where it keeps a guest's character in the campaign it plays. False without a campaign.
bool guest_character_path(const uint8_t* guest_id, wchar_t* path) {
    if (!g_have_character) return false;
    char campaign[33], guest[33];
    hex_words(g_character.more + 1, campaign);
    for (int i = 0; i < 16; i++) snprintf(guest + 2 * i, 3, "%02X", guest_id[i]);
    wchar_t folder[48], name[48];
    swprintf(folder, 48, L"\\guests\\%hs", campaign);
    swprintf(name, 48, L"%hs.dat", guest);
    return coop_path(folder, name, path);
}

// Host: a guest's character came whole: kept on disk for when the guest comes back. Call with g_lock held.
void store_guest_character(const GuestCharacter& guest) {
    char id[33];
    character_id(guest.character, id);
    wchar_t path[MAX_PATH];
    bool stored = guest_character_path(guest.guest_id, path) && write_character(path, guest.character, guest.face, guest.build);
    log_line("%s the guest's character %s (%s), face of %u bytes, build of %u bytes", stored ? "stored" : "could not store",
             guest.character.name, id, guest.face.size, guest.build.size);
}

// Host: asks each guest for the pieces of its face, then of its build, it still misses. Call with g_lock held.
void pull_guest_faces(SOCKET udp) {
    for (int i = 0; i < g_guest_character_count; i++) {
        GuestCharacter* guest = g_guest_characters[i];
        if (!guest->face.ready)
            ask_pieces(udp, guest->from, kAskGuestFace, guest->face);
        else
            ask_pieces(udp, guest->from, kAskGuestBuild, guest->build);
    }
}

// Host: what to ask a guest next for its character, or that it has it all.
void ask_guest_next(SOCKET udp, const sockaddr_in& from, GuestCharacter& guest) {
    if (!guest.face.ready)
        send_ask(udp, from, kAskGuestFace, first_missing(guest.face));
    else if (!guest.build.ready)
        send_ask(udp, from, kAskGuestBuild, first_missing(guest.build));
    else
        send_ask(udp, from, kAskGuestFace, kNothingMissing);
}

// Whether each guest's HUD shows, by the guest's address (host; written with g_lock held).
struct PeerHud {
    sockaddr_in peer;
    bool visible;
    ULONGLONG at;
};
PeerHud g_peer_huds[8];
int g_peer_hud_count = 0;

// The party's backpack on a guest's game. The host's DLL keeps a snapshot of the backpack (see
// build_backpack: u32 item count, then for each item u32 id, u32 size and the bytes that make the item
// on a client), with a version that changes whenever the backpack does. A guest asks for versions it
// does not have and the host sends the snapshot in pieces, as for the faces; the guest's DLL then puts
// the differences into its own game's backpack (see apply_backpack).
const uint32_t kBackpackChunk = 1200;
const uint32_t kBackpackMax = 1 << 20;
const uint32_t kBackpackPieces = (kBackpackMax + kBackpackChunk - 1) / kBackpackChunk;
struct Backpack {
    char* data;
    uint32_t size;
    uint32_t version;  // 0: none
    bool ready;        // host: built; guest: complete
    uint8_t pieces[kBackpackPieces];  // guest: which pieces came
};
Backpack g_backpack;          // host: the latest snapshot; guest: the one being received
Backpack g_backpack_pending;  // guest: a complete snapshot not put into the game yet
uint32_t g_backpack_have = 0; // guest: the newest version received whole
ULONGLONG g_backpack_asked = 0;

uint32_t backpack_first_missing(const Backpack& backpack) {
    if (!backpack.data) return 0;
    uint32_t pieces = (backpack.size + kBackpackChunk - 1) / kBackpackChunk, first = 0;
    while (first < pieces && backpack.pieces[first]) first++;
    return first;
}

// Host: up to 8 pieces of the snapshot from `first`. Call with g_lock held.
void send_backpack(SOCKET udp, const sockaddr_in& to, uint32_t first) {
    char datagram[9 + 16 + kBackpackChunk];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kBackpack;
    uint32_t pieces = (g_backpack.size + kBackpackChunk - 1) / kBackpackChunk;
    for (uint32_t piece = first; piece < first + 8 && piece < pieces; piece++) {
        uint32_t offset = piece * kBackpackChunk;
        uint32_t length = g_backpack.size - offset < kBackpackChunk ? g_backpack.size - offset : kBackpackChunk;
        memcpy(datagram + 9, &g_backpack.version, 4);
        memcpy(datagram + 13, &g_backpack.size, 4);
        memcpy(datagram + 17, &offset, 4);
        memcpy(datagram + 21, &length, 4);
        memcpy(datagram + 25, g_backpack.data + offset, length);
        sendto(udp, datagram, 25 + length, 0, (const sockaddr*)&to, sizeof to);
    }
}

// Guest: one piece; a snapshot that completes waits for the game's thread. Call with g_lock held.
void receive_backpack(const char* data, int size) {
    uint32_t version, total, offset, length;
    memcpy(&version, data, 4);
    memcpy(&total, data + 4, 4);
    memcpy(&offset, data + 8, 4);
    memcpy(&length, data + 12, 4);
    if (version <= g_backpack_have || total > kBackpackMax || (int)(16 + length) > size || offset + length > total ||
        offset % kBackpackChunk)
        return;
    if (g_backpack.version != version || !g_backpack.data) {
        free(g_backpack.data);
        g_backpack = {};
        g_backpack.data = (char*)malloc(total ? total : 1);
        if (!g_backpack.data) return;
        g_backpack.size = total;
        g_backpack.version = version;
    }
    if (total != g_backpack.size) return;
    memcpy(g_backpack.data + offset, data + 16, length);
    g_backpack.pieces[offset / kBackpackChunk] = 1;
    if (backpack_first_missing(g_backpack) * kBackpackChunk < total) return;
    free(g_backpack_pending.data);
    g_backpack_pending = g_backpack;
    g_backpack_pending.ready = true;
    g_backpack_have = version;
    g_backpack = {};
}

// Guest: asks for newer versions every second, and for missing pieces quickly. Call with g_lock held.
void ask_backpack(SOCKET udp, const sockaddr_in& host) {
    ULONGLONG now = GetTickCount64();
    if (now < g_backpack_asked + (g_backpack.data ? 30 : 1000)) return;
    g_backpack_asked = now;
    char ask[9 + 12];
    memcpy(ask, kSideMagic, 8);
    ask[8] = kAskBackpack;
    uint32_t first = backpack_first_missing(g_backpack);
    memcpy(ask + 9, &g_backpack_have, 4);
    memcpy(ask + 13, &g_backpack.version, 4);
    memcpy(ask + 17, &first, 4);
    sendto(udp, ask, sizeof ask, 0, (const sockaddr*)&host, sizeof host);
}

// A snapshot that the host's DLL keeps and a guest's DLL copies: versioned and sent in pieces, as the
// backpack is (the guest asks with `ask`, the host answers with `answer`).
struct Mirror {
    SideKind ask, answer;
    Backpack sending;    // host: the latest snapshot
    Backpack receiving;  // guest: the one coming
    Backpack pending;    // guest: a complete one not put into the game yet
    uint32_t have;       // guest: the newest version received whole
    ULONGLONG asked;
};

// Host: a new snapshot (the mirror takes `data`); the version changes only when the bytes do. Call
// with g_lock held. True when it changed.
bool mirror_offer(Mirror& mirror, char* data, uint32_t size) {
    Backpack& sending = mirror.sending;
    if (sending.ready && sending.size == size && memcmp(sending.data, data, size) == 0) {
        free(data);
        return false;
    }
    free(sending.data);
    sending.data = data;
    sending.size = size;
    sending.version++;
    sending.ready = true;
    return true;
}

// Host: up to 8 pieces from `first`. Call with g_lock held.
void mirror_send(SOCKET udp, const sockaddr_in& to, Mirror& mirror, uint32_t first) {
    const Backpack& sending = mirror.sending;
    char datagram[9 + 16 + kBackpackChunk];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = mirror.answer;
    uint32_t pieces = (sending.size + kBackpackChunk - 1) / kBackpackChunk;
    for (uint32_t piece = first; piece < first + 8 && (piece < pieces || (!pieces && piece == 0)); piece++) {
        uint32_t offset = piece * kBackpackChunk;
        uint32_t length = sending.size - offset < kBackpackChunk ? sending.size - offset : kBackpackChunk;
        uint32_t head[4] = {sending.version, sending.size, offset, length};
        memcpy(datagram + 9, head, sizeof head);
        memcpy(datagram + 25, sending.data + offset, length);
        sendto(udp, datagram, 25 + length, 0, (const sockaddr*)&to, sizeof to);
    }
}

// Host: a guest's ask (u32 version it has, u32 version it is receiving, u32 first piece it misses).
void mirror_answer(SOCKET udp, const sockaddr_in& from, Mirror& mirror, const char* body, int size) {
    if (size < 12 || !mirror.sending.ready) return;
    uint32_t values[3];
    memcpy(values, body, sizeof values);
    if (mirror.sending.version != values[0]) mirror_send(udp, from, mirror, values[1] == mirror.sending.version ? values[2] : 0);
}

// Guest: one piece; a snapshot that completes waits for the game's thread. Call with g_lock held.
void mirror_receive(Mirror& mirror, const char* body, int size) {
    uint32_t head[4];
    if (size < (int)sizeof head) return;
    memcpy(head, body, sizeof head);
    uint32_t version = head[0], total = head[1], offset = head[2], length = head[3];
    Backpack& receiving = mirror.receiving;
    if (version <= mirror.have || total > kBackpackMax || (int)(16 + length) > size || offset + length > total || offset % kBackpackChunk)
        return;
    if (receiving.version != version || !receiving.data) {
        free(receiving.data);
        receiving = {};
        receiving.data = (char*)malloc(total ? total : 1);
        if (!receiving.data) return;
        receiving.size = total;
        receiving.version = version;
    }
    if (total != receiving.size) return;
    memcpy(receiving.data + offset, body + 16, length);
    receiving.pieces[offset / kBackpackChunk] = 1;
    if (backpack_first_missing(receiving) * kBackpackChunk < total) return;
    free(mirror.pending.data);
    mirror.pending = receiving;
    mirror.pending.ready = true;
    mirror.have = version;
    receiving = {};
}

// Guest: asks for newer versions every second, and for missing pieces quickly. Call with g_lock held.
void mirror_ask(SOCKET udp, const sockaddr_in& host, Mirror& mirror) {
    ULONGLONG now = GetTickCount64();
    if (now < mirror.asked + (mirror.receiving.data ? 30 : 1000)) return;
    mirror.asked = now;
    char ask[9 + 12];
    memcpy(ask, kSideMagic, 8);
    ask[8] = mirror.ask;
    uint32_t values[3] = {mirror.have, mirror.receiving.version, backpack_first_missing(mirror.receiving)};
    memcpy(ask + 9, values, sizeof values);
    sendto(udp, ask, sizeof ask, 0, (const sockaddr*)&host, sizeof host);
}

// The journal entries' states (see the journal section below).
Mirror g_journal_mirror = {kAskJournal, kJournal, {}, {}, {}, 0, 0};
// The map pins' states on the client (see the map's pins below).
Mirror g_pins_mirror = {kAskPins, kPins, {}, {}, {}, 0, 0};
// The map's dynamic pins (see the map's dynamic pins below).
Mirror g_dynamic_pins_mirror = {kAskDynamicPins, kDynamicPins, {}, {}, {}, 0, 0};

// --- A map's fog of war on a guest's game ---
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
void* volatile g_map_listener = nullptr;  // host: the server map manager's listener (this of its handler)

uint32_t pack_bits(const uint8_t* in, uint32_t size, uint8_t* out) {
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
uint32_t unpack_bits(const uint8_t* in, uint32_t size, uint8_t* out, uint32_t limit) {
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
char* fog_record(uint32_t map) {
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
FogSnapshot g_fog_sent = {};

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
FogWanted g_fog = {};
uint32_t g_fog_requests = 0;
uint8_t* g_fog_bytes = nullptr;  // the last fog given to the game (it may still read them)

uint32_t fog_first_missing() {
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

// Call with g_lock held. True when the datagram was the DLLs' own.
bool side_datagram(SOCKET udp, const char* packet, int size, const sockaddr_in& from) {
    if (size < 9 || memcmp(packet, kSideMagic, sizeof kSideMagic) != 0) return false;
    uint8_t kind = (uint8_t)packet[8];
    uint32_t first = 0;
    if (size >= 13) memcpy(&first, packet + 9, 4);
    if (kind == kAskCharacter && g_host && g_have_character) {
        char reply[9 + sizeof(CustomCharacter)];
        memcpy(reply, kSideMagic, 8);
        reply[8] = kCharacter;
        memcpy(reply + 9, &g_character, sizeof g_character);
        sendto(udp, reply, sizeof reply, 0, (const sockaddr*)&from, sizeof from);
        bool listed = false;
        for (int i = 0; i < g_sent_character_count && !listed; i++)
            listed = g_sent_character[i].sin_addr.s_addr == from.sin_addr.s_addr && g_sent_character[i].sin_port == from.sin_port;
        if (!listed && g_sent_character_count < 16) {
            g_sent_character[g_sent_character_count++] = from;
            log_line("sent the save's character (%s) to a guest", g_character.name);
        }
    } else if (kind == kAskFace && g_host && g_have_character && size >= 13) {
        flatten_face();
        send_pieces(udp, from, kFace, g_face, first);
    } else if (kind == kFace && !g_host) {
        if (receive_piece(g_face, packet + 9, size - 9))
            log_line(g_face.size ? "got the host's character's face: %u bytes" : "the host's character has no face record (%u)", g_face.size);
    } else if (kind == kCharacter && !g_host && !g_have_character && size >= 9 + (int)sizeof(CustomCharacter)) {
        memcpy(&g_character, packet + 9, sizeof g_character);
        g_character.name[sizeof g_character.name - 1] = 0;
        g_have_character = true;
        log_line("got the host's character: %s (%d %d %d %d %d %d)", g_character.name, g_character.values[0],
                 g_character.values[1], g_character.values[2], g_character.values[3], g_character.values[4],
                 g_character.values[5]);
    } else if (kind == kHello && g_host && size >= 9 + 16) {
        // A guest about to connect: it makes a character first if it has none in this campaign.
        Welcome welcome = {};
        // A host that changes regions shuts its server down and starts another one for the new level:
        // it plays again once that level's party updates.
        welcome.playing = g_have_character && GetTickCount64() < g_party_alive_at + 2000;
        if (g_have_character) {
            memcpy(welcome.campaign, g_character.more + 1, sizeof welcome.campaign);
            wchar_t path[MAX_PATH];
            CustomCharacter known;
            Blob face = {};
            if (guest_character_path((const uint8_t*)packet + 9, path) && read_character(path, known, face, nullptr)) {
                welcome.known = 1;
                memcpy(welcome.name, known.name, sizeof welcome.name);
            }
            free(face.data);
        }
        char reply[9 + sizeof(Welcome)];
        memcpy(reply, kSideMagic, 8);
        reply[8] = kWelcome;
        memcpy(reply + 9, &welcome, sizeof welcome);
        sendto(udp, reply, sizeof reply, 0, (const sockaddr*)&from, sizeof from);
        log_line("a guest says hello: %s", !welcome.playing ? "no campaign loaded yet"
                                           : welcome.known ? welcome.name : "it has no character in this campaign yet");
    } else if (kind == kOfferCharacter && g_host && size >= 9 + 16 + (int)sizeof(CustomCharacter) + 4) {
        const uint8_t* guest_id = (const uint8_t*)packet + 9;
        uint32_t build_size = 0;  // an older guest sends none
        if (size >= 9 + 16 + (int)sizeof(CustomCharacter) + 8) memcpy(&build_size, packet + 9 + 16 + sizeof(CustomCharacter) + 4, 4);
        packet += 16;
        CustomCharacter offered;
        memcpy(&offered, packet + 9, sizeof offered);
        offered.name[sizeof offered.name - 1] = 0;
        GuestCharacter* guest = guest_character(from);
        if (!guest && g_guest_character_count < (int)(sizeof g_guest_characters / sizeof g_guest_characters[0]) &&
            (guest = (GuestCharacter*)calloc(1, sizeof(GuestCharacter))))
            g_guest_characters[g_guest_character_count++] = guest;
        if (!guest) return true;
        if (!guest->from.sin_port || !same_character(guest->character, offered)) {
            free(guest->face.data);
            free(guest->build.data);
            memset(guest, 0, sizeof *guest);
            guest->from = from;
            memcpy(guest->guest_id, guest_id, 16);
            guest->character = offered;
            char id[33];
            character_id(offered, id);
            // A guest that comes back brings the character the host already keeps: no need to send it again.
            wchar_t path[MAX_PATH];
            CustomCharacter kept;
            Blob face = {}, build = {};
            bool known = guest_character_path(guest_id, path) && read_character(path, kept, face, &build) && same_character(kept, offered);
            if (known) {
                guest->face = face;
                // The build this host kept is the character's as it went on in this campaign: it wins
                // over the one the guest's game made with the character.
                if (build.size || !build_size) {
                    guest->build = build;
                } else {
                    free(build.data);
                    guest->build = {};
                }
            } else {
                free(face.data);
                free(build.data);
            }
            if (!guest->build.ready && !build_size) guest->build.ready = true;
            log_line("a guest brings its own character: %s (%s; class %d, subclass %d, gender %d, race %d), build of %u bytes%s", offered.name,
                     id, offered.values[0], offered.values[1], offered.values[3], offered.values[4], build_size,
                     known ? (guest->build.ready ? ", already kept here" : ", kept here without a build") : "");
        }
        ask_guest_next(udp, from, *guest);
    } else if ((kind == kGuestFace || kind == kGuestBuild) && g_host) {
        GuestCharacter* guest = guest_character(from);
        if (guest && receive_piece(kind == kGuestFace ? guest->face : guest->build, packet + 9, size - 9)) {
            if (guest->face.ready && guest->build.ready) store_guest_character(*guest);
            ask_guest_next(udp, from, *guest);
        }
    } else if (kind == kWears && !g_host && size >= 9 + 4) {
        Wears wears = {};
        memcpy(&wears, packet + 9, size - 9 < (int)sizeof wears ? size - 9 : sizeof wears);
        if (wears.count > 4) wears.count = 4;
        if (memcmp(&wears, &g_worn, sizeof wears) != 0)
            for (uint32_t i = 0; i < wears.count; i++)
                log_line("the host says: party slot %d wears a guest's character, head id %d", wears.faces[i].index, wears.faces[i].head_id);
        g_worn = wears;
    } else if (kind == kAskGuestFace && !g_host && g_have_mine && size >= 13) {
        if (first == kNothingMissing) {
            if (!g_mine_taken) log_line("the host has your character %s", g_mine.name);
            g_mine_taken = true;
        } else {
            send_pieces(udp, from, kGuestFace, g_my_face, first);
        }
    } else if (kind == kAskGuestBuild && !g_host && g_have_mine && size >= 13 && first != kNothingMissing) {
        send_pieces(udp, from, kGuestBuild, g_my_build, first);
    } else if (kind == kScreenState && g_host && size >= 10) {
        PeerHud* hud = nullptr;
        for (int i = 0; i < g_peer_hud_count && !hud; i++)
            if (g_peer_huds[i].peer.sin_addr.s_addr == from.sin_addr.s_addr && g_peer_huds[i].peer.sin_port == from.sin_port) hud = &g_peer_huds[i];
        if (!hud && g_peer_hud_count < 8) hud = &g_peer_huds[g_peer_hud_count++];
        if (hud) *hud = {from, packet[9] != 0, GetTickCount64()};
    } else if (kind == kAskBackpack && g_host && size >= 9 + 12) {
        uint32_t have, receiving, missing;
        memcpy(&have, packet + 9, 4);
        memcpy(&receiving, packet + 13, 4);
        memcpy(&missing, packet + 17, 4);
        if (g_backpack.ready && g_backpack.version != have) send_backpack(udp, from, receiving == g_backpack.version ? missing : 0);
    } else if (kind == kBackpack && !g_host && size >= 9 + 16) {
        receive_backpack(packet + 9, size - 9);
    } else if (kind == kAskFog && g_host && size >= 9 + 12) {
        uint32_t values[3];
        memcpy(values, packet + 9, sizeof values);
        send_fog(udp, from, values[0], values[1], values[2]);
    } else if (kind == kFog && !g_host && size >= 9 + 24) {
        receive_fog(packet + 9, size - 9);
    } else if (kind == kAskJournal && g_host) {
        mirror_answer(udp, from, g_journal_mirror, packet + 9, size - 9);
    } else if (kind == kJournal && !g_host) {
        mirror_receive(g_journal_mirror, packet + 9, size - 9);
    } else if (kind == kAskPins && g_host) {
        mirror_answer(udp, from, g_pins_mirror, packet + 9, size - 9);
    } else if (kind == kPins && !g_host) {
        mirror_receive(g_pins_mirror, packet + 9, size - 9);
    } else if (kind == kAskDynamicPins && g_host) {
        mirror_answer(udp, from, g_dynamic_pins_mirror, packet + 9, size - 9);
    } else if (kind == kDynamicPins && !g_host) {
        mirror_receive(g_dynamic_pins_mirror, packet + 9, size - 9);
    }
    return true;
}

// Guest: tells the host every second whether its HUD shows. Call with g_lock held.
extern volatile bool g_hud_visible;
ULONGLONG g_hud_state_sent = 0;
void send_screen_state(SOCKET udp, const sockaddr_in& host) {
    ULONGLONG now = GetTickCount64();
    if (now < g_hud_state_sent + 1000) return;
    g_hud_state_sent = now;
    char datagram[10];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kScreenState;
    datagram[9] = g_hud_visible ? 1 : 0;
    sendto(udp, datagram, sizeof datagram, 0, (const sockaddr*)&host, sizeof host);
}

// Guest: asks the host for its character, once a second until it answers. Call with g_lock held.
void ask_character(SOCKET udp, const sockaddr_in& host) {
    if (g_host || g_have_character) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_character_asked + 1000) return;
    g_character_asked = now;
    char ask[9];
    memcpy(ask, kSideMagic, 8);
    ask[8] = kAskCharacter;
    sendto(udp, ask, sizeof ask, 0, (const sockaddr*)&host, sizeof host);
}

// Guest: asks for the first piece of the host's face it is missing. Call with g_lock held.
void ask_face(SOCKET udp, const sockaddr_in& host) {
    if (g_host || !g_have_character) return;
    ask_pieces(udp, host, kAskFace, g_face);
}

// The client's fade manager has one channel per kind of fade, as the level's FadeEntityData flags name
// them: 1 screen, 5 UI, 7 audio, 8 movie, 9 rumble, 10 input block. A level starts with a fade entity
// that fades out the audio and blocks the input, and fades them back in once the player has spawned
// from the save. A guest never loads the save, so on the guest both stay faded out: no sound, and
// every key is ignored (the input reader drops all bindings while channel 10 is above zero). After
// the guest's UI starts playing, the DLL asks the fade manager to fade both back in, for a minute at
// most, so that the level's own fades later on are left alone.
const uintptr_t kFadeManager = 0x1429CB358;  // pointer to the client's fade manager
const uintptr_t kFadeIn = 0x1439EE997;
const int kFadeAudioValue = 0x124;  // current value of channel 7 (1 = faded out)
const int kFadeInputValue = 0x19C;  // channel 10
const int kUiStatePlaying = 5;
// (fade manager, name, screen channel 0-3 or 4 = none, UI 0-1 or 2, audio 0-1 or 2, movie, rumble, input,
//  seconds, ?, callback, ?)
typedef void (*FadeInFn)(void* fade, const char* name, int screen, int ui, int audio, bool movie, bool rumble, bool input,
                         float seconds, float unknown, void* callback, void* other);
ULONGLONG g_unblock_from = 0;  // guest: when its UI started playing; 0 = nothing to watch
ULONGLONG g_unblock_last = 0;
int g_unblock_tries = 0;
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

int receive_hook(MemorySocket* socket, void* buffer, int capacity, int* extra) {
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
        static char packet[65536];  // any datagram fits, so an oversized one is seen and dropped whole (g_lock held)
        sockaddr_in from = {};
        int from_size = sizeof from;
        int got = recvfrom(udp, packet, sizeof packet, 0, (sockaddr*)&from, &from_size);
        // The DLLs' own datagrams are taken out here; the game gets the next one.
        for (int skipped = 0; got > 0 && got <= kMaxPacket && from_size == sizeof from && skipped < 64 &&
                              side_datagram(udp, packet, got, from);
             skipped++) {
            if (g_host && packet[8] != kHello) heard_from(from);
            from_size = sizeof from;
            got = recvfrom(udp, packet, sizeof packet, 0, (sockaddr*)&from, &from_size);
        }
        // An empty or oversized datagram cannot be a packet of the game: drop it.
        if (got > kMaxPacket) {
            if (g_oversized++ < 5) log_line("dropped a datagram of %d bytes on UDP port %d (more than %d)", got, port, kMaxPacket);
        } else if (got > 0 && from_size == sizeof from && side_datagram(udp, packet, got, from)) {
            if (g_host && packet[8] != kHello) heard_from(from);
        } else if (got > 0 && from_size == sizeof from) {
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

bool send_hook(MemorySocket* socket, const void* data, int size, int extra) {
    int port = bound_port(socket);
    if (!port || !is_remote(socket->peer)) return g_send(socket, data, size, extra);
    sockaddr_in to;
    memcpy(&to, socket->peer.bytes, sizeof to);
    EnterCriticalSection(&g_lock);
    use_host_encoding();
    SOCKET udp = open_twin(port);
    bool sent = udp != INVALID_SOCKET && sendto(udp, (const char*)data, size, 0, (sockaddr*)&to, sizeof to) == size;
    for (int i = 0; sent && i < g_twin_count; i++)
        if (g_twins[i].udp == udp) g_twins[i].sent++;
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

void* destroy_hook(MemorySocket* socket, unsigned flags) {
    int port = bound_port(socket);
    if (port) {
        EnterCriticalSection(&g_lock);
        close_twin(port);
        LeaveCriticalSection(&g_lock);
    }
    return g_destroy(socket, flags);
}

bool setup_hook(void* self, int mode, void* factory, int arg4, bool arg5) {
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

// --- Which stream manager fails to read a packet (only with ANCHOR_TRACE) ---

struct ListNode {
    ListNode* next;
    ListNode* previous;
    void* item;
};

struct List {  // the head is the list's own first two fields
    ListNode* next;
    ListNode* previous;
    int count;
    int unused[3];
};

struct StreamSet {
    void** methods;
    void* unknown[2];
    List first;   // these read from the packet's bits
    List second;  // these read after the position is rounded up to a whole byte
};

struct StreamManager {
    struct Methods {
        void* destroy;
        bool (*read)(StreamManager*, void* stream);
    }* methods;
};

// The reading side of the engine's bit stream.
unsigned stream_bits(const void* stream) { return *(const uint32_t*)((const char*)stream + 0x18); }
unsigned stream_position(const void* stream) { return *(const uint32_t*)((const char*)stream + 0x38); }

// Bits are stored first-to-last from each byte's highest bit.
unsigned peek_bits(const void* stream, unsigned position, unsigned count) {
    const uint8_t* data = *(const uint8_t* const*)((const char*)stream + 0x10);
    unsigned value = 0;
    for (unsigned i = position; i < position + count; i++) value = value << 1 | (data[i / 8] >> (7 - i % 8) & 1);
    return value;
}

void log_bits(const void* stream, unsigned from, unsigned to) {
    char text[1100];
    unsigned used = 0;
    if (to > stream_bits(stream)) to = stream_bits(stream);
    for (unsigned i = from; i < to && used < sizeof text - 2; i++) {
        if (i > from && (i - from) % 8 == 0) text[used++] = ' ';
        text[used++] = '0' + peek_bits(stream, i, 1);
    }
    text[used] = 0;
    log_line("    bits from %u: %s", from, text);
}

typedef void* (*CreateGhostFn)(void* self, void* stream, unsigned id);
CreateGhostFn g_create_ghost = nullptr;
int g_ghosts_logged = 0;

void* create_ghost_hook(void* self, void* stream, unsigned id) {
    unsigned from = stream_position(stream);
    unsigned number = peek_bits(stream, from, *(const int*)kGhostClassBits);
    struct Class {
        const char* name;
        void* create;
    };
    struct Classes {
        Class* begin;
        Class* end;
    }* classes = *(Classes**)kGhostClasses;
    const char* name = number < (unsigned)(classes->end - classes->begin) ? classes->begin[number].name : "?";
    void* ghost = g_create_ghost(self, stream, id);
    EnterCriticalSection(&g_lock);
    if (!ghost || g_ghosts_logged++ < g_trace)
        log_line("ghost %u of class %u (%s): %s, bits %u to %u", id, number, name, ghost ? "made" : "NOT MADE", from,
                 stream_position(stream));
    LeaveCriticalSection(&g_lock);
    return ghost;
}

// The ghost stream manager, as far as its reading of a packet goes.
struct GhostManager {
    void** methods;
    char unknown1[0x260];
    struct Before {
        struct Methods {
            void* unknown;
            void (*read)(Before*, void* stream);
        }* methods;
    }* before;  // +0x268: reads what precedes the new and changed ghosts
    void* factory;
    struct Clock {
        struct Methods {
            void (*set)(Clock*, float);
        }* methods;
    }* clock;       // +0x278
    void** ghosts;  // +0x280: by ghost number
    char unknown2[0x78];
    float time;  // +0x300
    char unknown3[0x24];
    int number_bits;  // +0x328
    char unknown4[0x1C];
    int packets;     // +0x348
    unsigned flags;  // +0x34C
};

static_assert(offsetof(GhostManager, before) == 0x268 && offsetof(GhostManager, ghosts) == 0x280 &&
              offsetof(GhostManager, time) == 0x300 && offsetof(GhostManager, number_bits) == 0x328 &&
              offsetof(GhostManager, flags) == 0x34C, "layout of the ghost stream manager");

int g_ghost_packets = 0;

// Does what the game's routine at kGhostManagerRead does, and logs each entry of the first packets
// and of a packet that fails.
bool read_ghosts(GhostManager* manager, void* stream) {
    bool (*read_bool)(void*) = (bool (*)(void*))kReadBool;
    unsigned (*read_bits)(void*, unsigned) = (unsigned (*)(void*, unsigned))kReadBits;
    bool (*remove)(GhostManager*, void*) = (bool (*)(GhostManager*, void*))kGhostRemove;
    bool (*update)(GhostManager*, void*) = (bool (*)(GhostManager*, void*))kGhostUpdate;
    bool verbose = g_ghost_packets++ < 3;

    unsigned start = stream_position(stream);
    manager->time = read_bool(stream) ? ((float (*)(void*))kReadFloat)(stream) : 0.0f;
    if (manager->clock) manager->clock->methods->set(manager->clock, manager->time);
    manager->flags = (manager->flags & ~2u) | (read_bits(stream, 1) & 1) << 1;
    unsigned count = read_bits(stream, manager->number_bits);
    if (verbose)
        log_line("ghost packet: time %f, flag %u, %u entries, header bits %u to %u, stream methods %p", manager->time,
                 manager->flags >> 1 & 1, count, start, stream_position(stream), *(void**)stream);
    unsigned done = 0;
    bool ok = true, updates = false;
    while (ok && done < count) {
        unsigned from = stream_position(stream);
        if (!updates && !read_bool(stream)) {
            updates = true;
            manager->before->methods->read(manager->before, stream);
            if (verbose) log_line("  before the new and changed ghosts: bits %u to %u", from, stream_position(stream));
            from = stream_position(stream);
        }
        unsigned at = updates ? from : from + 1;
        unsigned number = peek_bits(stream, at, manager->number_bits);
        unsigned is_new = updates ? peek_bits(stream, at + manager->number_bits, 1) : 0;
        bool known = manager->ghosts[number] != nullptr;
        ok = updates ? update(manager, stream) : remove(manager, stream);
        if (verbose || !ok)
            log_line("  entry %u: %s ghost %u (%s here), bits %u to %u, %s", done, !updates ? "remove" : is_new ? "new" : "change",
                     number, known ? "known" : "not known", from, stream_position(stream), ok ? "ok" : "FAILED");
        done++;
    }
    if (ok) manager->packets++;
    return ok;
}

// What one side keeps about a ghost it sends to the other side.
struct GhostInfo {
    void* unknown1;
    void* ghost;
    char unknown2[0x10];
    uint16_t number;  // +0x20
    char unknown3[0x46];
    int state;  // +0x68: 2 when the other side has it
};
static_assert(offsetof(GhostInfo, number) == 0x20 && offsetof(GhostInfo, state) == 0x68, "layout of a ghost's record");

struct PointerVector {
    void** begin;
    void** end;
    int count() const { return (int)(end - begin); }
};

typedef uintptr_t (*WriteGhostsFn)(void* manager, void* stream, void* a3, void* a4);
WriteGhostsFn g_write_ghosts = nullptr;
struct Watched {
    void* manager;
    int logged;
} g_watched[8];
int g_watched_next = 0;

void log_ghost_records(const char* when, void* manager) {
    PointerVector* waiting = (PointerVector*)((char*)manager + 0x1C8);
    PointerVector* records = (PointerVector*)((char*)manager + 0x1E8);
    char text[900];
    int used = 0;
    for (int i = 0; i < records->count() && i < 40; i++) {
        GhostInfo* info = (GhostInfo*)records->begin[i];
        used += snprintf(text + used, sizeof text - used, "%u:%d ", info->number, info->state);
    }
    text[used] = 0;
    log_line("  %s: %d ghosts waiting, %d records (number:state) %s", when, waiting->count(), records->count(), text);
}

// Logs what a side sends, for the first packets of each connection that carry ghosts.
uintptr_t write_ghosts_hook(void* manager, void* stream, void* a3, void* a4) {
    PointerVector* waiting = (PointerVector*)((char*)manager + 0x1C8);
    PointerVector* records = (PointerVector*)((char*)manager + 0x1E8);
    Watched* watched = nullptr;
    for (Watched& one : g_watched)
        if (one.manager == manager) watched = &one;
    if (!watched) {
        watched = &g_watched[g_watched_next++ % 8];
        *watched = {manager, 0};
    }
    // A manager with nothing to send is a new one: the address of an old one can be used again.
    if (!waiting->count() && !records->count()) watched->logged = 0;
    unsigned from = *(uint32_t*)((char*)stream + 0x1C);
    char before[64];
    snprintf(before, sizeof before, "%d waiting, %d records", waiting->count(), records->count());
    uintptr_t result = g_write_ghosts(manager, stream, a3, a4);
    unsigned to = *(uint32_t*)((char*)stream + 0x1C);
    if (watched->logged < 8 && (to > from + 15 || result != 3) && (waiting->count() || records->count())) {
        watched->logged++;
        log_line("ghost manager %p wrote bits %u to %u, result %d; before: %s", manager, from, to, (int)result, before);
        log_ghost_records("after", manager);
    }
    return result;
}

typedef void (*FateFn)(void* manager, int fate, void* record);
FateFn g_fate = nullptr;
struct Fates {
    void* manager;
    unsigned count[4];
    unsigned reported[4];
} g_fates[8];
int g_fates_next = 0;
ULONGLONG g_last_report = 0;

void report_fates();

void fate_hook(void* manager, int fate, void* record) {
    EnterCriticalSection(&g_lock);
    Fates* fates = nullptr;
    for (Fates& one : g_fates)
        if (one.manager == manager) fates = &one;
    if (!fates) {
        fates = &g_fates[g_fates_next++ % 8];
        *fates = {manager, {}, {}};
    }
    fates->count[fate >= 0 && fate < 3 ? fate : 3]++;
    report_fates();
    LeaveCriticalSection(&g_lock);
    g_fate(manager, fate, record);
}

// Call with g_lock held. Every 10 seconds: datagrams through each UDP port, and the fate of the
// packets each ghost manager sent.
void report_fates() {
    ULONGLONG now = GetTickCount64();
    if (now - g_last_report < 10000) return;
    g_last_report = now;
    for (int i = 0; i < g_twin_count; i++) {
        Twin& twin = g_twins[i];
        log_line("UDP port %d since the last report: %u datagrams sent, %u received", twin.port,
                 twin.sent - twin.reported_sent, twin.received - twin.reported_received);
        twin.reported_sent = twin.sent;
        twin.reported_received = twin.received;
    }
    for (Fates& one : g_fates) {
        if (!one.manager || !memcmp(one.count, one.reported, sizeof one.count)) continue;
        log_line("ghost manager %p, packets since the last report: %u delivered, %u lost, %u forgotten, %u other",
                 one.manager, one.count[1] - one.reported[1], one.count[0] - one.reported[0],
                 one.count[2] - one.reported[2], one.count[3] - one.reported[3]);
        memcpy(one.reported, one.count, sizeof one.count);
    }
}

// Does what the game's own routine does, and reports the packet when it is not read to its end:
// that is when the game drops the connection with reason 6.
bool read_set_hook(StreamSet* set, void* stream) {
    struct Step {
        void* methods;
        unsigned from, to;
        bool ok;
    } steps[32];
    int used = 0, index = 0;
    bool ok = true;
    unsigned start = stream_position(stream);
    unsigned mask = ((unsigned (*)(void*, unsigned))kReadBits)(stream, set->first.count + set->second.count);
    for (int pass = 0; pass < 2 && ok; pass++) {
        List* list = pass ? &set->second : &set->first;
        if (pass && (stream_position(stream) & 7)) ((bool (*)(void*, unsigned))kSkipBits)(stream, -stream_position(stream) & 7);
        for (ListNode* node = list->next; node != (ListNode*)list && ok; node = node->next, index++) {
            if (!(mask >> (index & 31) & 1)) continue;
            StreamManager* manager = (StreamManager*)node->item;
            unsigned from = stream_position(stream);
            if (g_watch_ghost_reads && (uintptr_t)manager->methods == kGhostManagerMethods) {
                ok = read_ghosts((GhostManager*)manager, stream);
            } else {
                ok = manager->methods->read(manager, stream);
            }
            if (used < 32) steps[used++] = {(void*)manager->methods, from, stream_position(stream), ok};
        }
    }
    if (!ok || stream_position(stream) != stream_bits(stream)) {
        EnterCriticalSection(&g_lock);
        if (g_bad_reads++ < 20) {
            log_line("packet not read to its end: %u bits, started at %u, stopped at %u; %d + %d stream managers, mask %x",
                     stream_bits(stream), start, stream_position(stream), set->first.count, set->second.count, mask);
            for (int i = 0; i < used; i++) {
                log_line("  stream manager with method table %p: bits %u to %u, %s", steps[i].methods, steps[i].from,
                         steps[i].to, steps[i].ok ? "ok" : "FAILED");
                if (!steps[i].ok) log_bits(stream, steps[i].from, steps[i].to + 256);
            }
        }
        LeaveCriticalSection(&g_lock);
    }
    return ok;
}

// Guest: a host that travels to another region shuts its server down ("Server shutdown") and starts
// one for the new level. The game would go back to the main menu with "You have lost your connection
// to the session"; instead the guest's game stays where it is, asks the host until it plays the new
// level, and connects to it from there, which loads the level as a join does (see ask_host). Should
// that not happen within a minute and a half, the game goes back to the main menu and asks from there
// (see ui_state_changed_hook).
bool g_follow_host = false;       // ask the host again once back in the main menu
bool g_follow_in_level = false;   // asking the host again without leaving the level
bool g_following = false;         // from the host's "Server shutdown" until this game plays again
ULONGLONG g_follow_since = 0;
const ULONGLONG kFollowWait = 90000;
extern char g_join_address[];
void start_asking_host(float delay);
void post_exit_to_menu();

void lost_hook(void* self, int reason, const Text* text) {
    int length = text && text->begin && text->end > text->begin ? (int)(text->end - text->begin) : 0;
    EnterCriticalSection(&g_lock);
    log_line("the client's connection ended: reason %d, text '%.*s'", reason, length < 400 ? length : 400,
             length ? text->begin : "");
    bool shutdown = length == 15 && memcmp(text->begin, "Server shutdown", 15) == 0;
    if (!g_host && g_join_address[0] && (shutdown || g_following)) {
        g_worn = {};
        if (!g_following) g_follow_since = GetTickCount64();
        g_following = true;
        g_follow_in_level = true;
        log_line(shutdown ? "the host closed its level (a change of region?): this game waits for its next level and follows it"
                          : "the connection ended while following the host: this game asks it again");
        LeaveCriticalSection(&g_lock);
        start_asking_host(1.0f);
        return;  // no "lost connection" and no main menu
    }
    if (g_trace) {
        log_line("  possible return addresses on the stack, innermost first:");
        log_stack();
    }
    LeaveCriticalSection(&g_lock);
    g_lost(self, reason, text);
}

// --- Host: give each guest a companion to control ---
//
// The campaign's server has a party manager. Each member of the party (the Inquisitor and the
// companions) has a slot; a companion's character is driven by an AI player of the server. In single
// player the local player switches characters by queueing a request that the party manager carries
// out in its update: the requester gets the member's character and the AI player is put aside.
// A guest that connects gets a player of its own on the server, with no character, and its screen
// stays black: the level faded the game in before it arrived. So, for every guest that has entered
// the level, the host's DLL:
//   1. queues a switch of the guest's player to the first companion that an AI player drives;
//   2. undoes what that switch does to the host: the switch makes that member the party leader (whom
//      the companions follow) and tells every client it is selected (the camera follows it);
//   3. marks the member as the guest's and queues the notice that tells the guest's client which
//      member is its own;
//   4. once that notice is sent, tells the guest's client to fade the game in.
// It all runs in the party manager's update, on the server's thread, where the game itself does it.

const uintptr_t kPartyUpdateMethods = 0x141E4DEB0;  // method table at party manager +0x180
const uintptr_t kPartyUpdate = 0x1433A5314;         // entry 2: void(party manager + 0x180)
const int kPartyUpdateSlot = 2;
const int kPartyUpdateOffset = 0x180;
const uintptr_t kServerGlobals = 0x142A521E0;  // pointer: +8 message dispatcher, +0x60 players, +0x68 connections
const uintptr_t kFirstHuman = 0x143BA4171;     // player*(players): the first player that is not an AI (the host)
const uintptr_t kConnectionOf = 0x143B64C6E;   // connection*(connections, player)
const uintptr_t kSendMessage = 0x143B72DFF;    // void(connection, message)
const uintptr_t kPostMessage = 0x14304BB4D;    // void(dispatcher, message)
const uintptr_t kSelectedMessage = 0x144B05556;  // makes a PartyManagerPartyMemberSelectedMessage; +0x40 member id
const uintptr_t kFadeMessage = 0x144BE09D1;      // makes a NetworkScreenFadeMessage; +0x40 seconds, +0x44 1 = to black,
                                                 // +0x45 1 = also the input block (the client fades the screen and the UI)
const uintptr_t kStringRelease = 0x143010A8C;    // releases the string at fade message +0x48
const uintptr_t kMessageRelease = 0x143C67DC9;   // void(message)

// Party manager fields.
const int kSlots = 0x220;           // vector of member slots, 0xE0 bytes each
const int kSlotSize = 0xE0;
const int kLeader = 0x5C0;          // the leader's slot
const int kSwitchQueue = 0x640;     // vector of {player, slot index}
const int kSpawnNoticeQueue = 0x660;  // vector of {player, slot}: "member spawned" notices to send
// Member slot fields.
const int kSlotCharacter = 0x08;  // weak reference: pointer to a pointer to character + 8
const int kSlotId = 0x10;
const int kSlotHuman = 0x20;      // the human player that controls the member
const int kSlotIndex = 0x28;
const int kSlotOwner = 0x38;      // player id sent in "member spawned": the client whose id it is takes it as its own
// Server player and character fields.
const int kPlayerId = 0x38;
const int kPlayerIsAi = 0x13A8;
const int kPlayerCharacter = 0x1488;
const int kPlayerEntered = 0x155E;  // set once the player's client was told it is in the game
const int kPlayerList = 0x260;      // in the player list object: vector of players
const int kCharacterPlayer = 0x268;
const int kSpareAis = 0x5C8;          // in the party manager: vector of AI players without a character
const int kNotified = 0x608;          // in the party manager: vector of human players told about the party
const int kConnectionPeer = 0x618;    // in a server connection: the client's address (sockaddr)
const uintptr_t kSetCharacter = 0x143BAA52F;    // void(player, character or null)
const uintptr_t kEnterCharacter = 0x143B9C403;  // void(player, character): the player takes control of it
const uintptr_t kPartyHandlerMethods = 0x141E4DEA0;  // method table at party manager +0x178
const uintptr_t kPartyHandler = 0x1433A15ED;         // entry 0: (party manager + 0x178, message)
const int kPartyHandlerOffset = 0x178;
const uint32_t kServerPlayerCategory = 0xF3C93DD3;
const uint32_t kPartyCategory = 0x99B68D58;
const uint32_t kRequestSwitch = 0x3E1DD5EE;  // PartyManagerRequestPartyMemberSwitchMessage: +0x40 member id
const int kMessageConnection = 0x28;          // in a message from a client: the server connection it came by
const int kConnectionPlayer = 0xB78;          // in a server connection: its player
const uint32_t kServerPlayerDestroy = 0xE0BFD57A;  // ServerPlayerDestroyMessage, player at +0x28
const uintptr_t kPlayerLeaving = 0x143BA4C46;   // (player): marks it as leaving
const uintptr_t kCloseConnection = 0x143B66204; // (manager, connection, reason, text): takes it off the list, destroys it
const int kConnectionManager = 0xB70;            // server connection: the manager that lists it
const ULONGLONG kGuestSilence = 20000;             // ms without a packet after which a guest is taken as gone
// What the party manager sends when the party has spawned (0x1433995D2), which a guest that joins
// later never received: without it the guest's game shows no HUD.
const uintptr_t kQueueSpawnNotices = 0x1433A92F5;  // void(party, player): "member spawned" of every member to that player
// The party manager's own way to give a member to a human player (multiplayer): it takes the
// character from its AI player (put aside, to be deleted), gives it to the player, puts the player
// in the character's team, adds it to the players told about the party, queues the "member spawned"
// notices for it (last argument), and makes the member leader only if there is none.
const uintptr_t kAssignMember = 0x1433AAAC2;  // bool(party, player, slot, notify)
// A player that joins a campaign has no team (0), and giving it a character first sets the
// character to the player's team, so the member would leave the party's team (1): the guest gets the
// character's team before.
const uintptr_t kSetTeam = 0x143BAAB1A;  // void(player, team): sets the team, its character's, and replicates it
const int kPlayerTeam = 0x13AC;
const int kCharacterTeam = 0x12C;
const uintptr_t kSendMakeup = 0x1433A98E3;         // void(party): the party's makeup to every notified player
const uintptr_t kAllSpawnedMessage = 0x144B0517D;  // makes PartyManagerAllPartyMembersSpawnedMessage; +0x40, +0x44 counts
const uintptr_t kSwitchingMessage = 0x144B05595;   // makes PartyManagerPartyMemberSwitchingChangedMessage; +0x40 allowed
const int kMemberInfos = 0x1E0;                    // in the party manager: vector of member slot pointers
const uintptr_t kRunSwitches = 0x1433ACBB4;        // void(party): carries out the switch queue, then empties it

struct Vector {
    char* begin;
    char* end;
    char* capacity;
};

// Removes the 16-byte entries whose first half is `first`.
void drop_pairs(Vector* vector, uint64_t first) {
    char* out = vector->begin;
    for (char* at = vector->begin; at < vector->end; at += 16) {
        if (((uint64_t*)at)[0] == first) continue;
        if (out != at) memcpy(out, at, 16);
        out += 16;
    }
    vector->end = out;
}

void drop_pointer(Vector* vector, void* value) {
    char* out = vector->begin;
    for (char* at = vector->begin; at < vector->end; at += 8) {
        if (*(void**)at == value) continue;
        if (out != at) memcpy(out, at, 8);
        out += 8;
    }
    vector->end = out;
}

bool holds_pair(const Vector* vector, uint64_t first, uint64_t second) {
    for (const char* at = vector->begin; at < vector->end; at += 16)
        if (((const uint64_t*)at)[0] == first && ((const uint64_t*)at)[1] == second) return true;
    return false;
}

template <typename T>
T& field(void* object, int offset) {
    return *(T*)((char*)object + offset);
}

void* slot_character(void* slot) {
    void** reference = field<void**>(slot, kSlotCharacter);
    if (!reference || !*reference) return nullptr;
    return (char*)*reference - 8;
}

void* server_globals() { return *(void**)kServerGlobals; }

void* connection_of(void* player) {
    void* connections = field<void*>(server_globals(), 0x68);
    return connections ? ((void* (*)(void*, void*))kConnectionOf)(connections, player) : nullptr;
}

// Tells one connection (and, with `local`, the server itself) that a member is selected.
void send_selected(void* connection, bool local, uint32_t member) {
    alignas(16) uint8_t message[0x100] = {};
    ((void (*)(void*))kSelectedMessage)(message);
    field<uint32_t>(message, 0x40) = member;
    if (local) ((void (*)(void*, void*))kPostMessage)((char*)server_globals() + 8, message);
    if (connection) ((void (*)(void*, void*))kSendMessage)(connection, message);
    ((void (*)(void*))kMessageRelease)(message);
}

// The party state a client gets when the party spawns, sent to one guest.
void send_party_state(char* party, void* player, void* connection) {
    // The makeup goes to the notified players: for this call, the guest alone.
    Vector& notified = field<Vector>(party, kNotified);
    Vector saved = notified;
    void* only[1] = {player};
    notified = {(char*)only, (char*)(only + 1), (char*)(only + 1)};
    ((void (*)(void*))kSendMakeup)(party);
    notified = saved;

    Vector& infos = field<Vector>(party, kMemberInfos);
    uint32_t members = (uint32_t)((infos.end - infos.begin) / 8), complete = 0;
    for (char* at = infos.begin; at < infos.end; at += 8) {
        void* slot = *(void**)at;
        complete += field<uint32_t>(slot, 0) == 3 && field<uint32_t>(slot, 4) == 3 &&
                    field<uint32_t>(slot, kSlotId) == field<uint32_t>(slot, kSlotId + 4);
    }
    alignas(16) uint8_t message[0x100] = {};
    ((void (*)(void*))kAllSpawnedMessage)(message);
    field<uint32_t>(message, 0x40) = members;
    field<uint32_t>(message, 0x44) = complete;
    ((void (*)(void*, void*))kSendMessage)(connection, message);
    ((void (*)(void*))kMessageRelease)(message);

    alignas(16) uint8_t switching[0x100] = {};
    ((void (*)(void*))kSwitchingMessage)(switching);
    field<uint8_t>(switching, 0x40) = 1;
    ((void (*)(void*, void*))kSendMessage)(connection, switching);
    ((void (*)(void*))kMessageRelease)(switching);

    log_line("guest player %p was sent the party: %u members, %u complete", player, members, complete);
}

void send_fade_in(void* connection, float seconds) {
    alignas(16) uint8_t message[0x100] = {};
    ((void (*)(void*))kFadeMessage)(message);
    field<float>(message, 0x40) = seconds;
    field<uint8_t>(message, 0x44) = 0;
    field<uint8_t>(message, 0x45) = 1;
    ((void (*)(void*, void*))kSendMessage)(connection, message);
    ((void (*)(void*))kStringRelease)(message + 0x48);
    ((void (*)(void*))kMessageRelease)(message);
}

// A guest's own character in the party. The guest takes a companion's slot; the slot's character is
// made again from the Inquisitor's blueprints for the guest's class, gender and race (see the spawner
// hook), with a build of its own in the party's member cache, under a key made from the character's
// ID, so that the companion's build stays the companion's. Each client draws it with the guest's face:
// its appearance component gets a head id of its own (see wear_face). When the guest leaves, the slot is
// made again as the companion, the guest character's build first kept under its key.
//
// The party makes a slot's character again when the slot's wanted look (+0xDC) differs from its current
// one (+0xD8) and the manager is marked for reconciliation (+0x1A8): it takes the character away (the
// member's build goes to the cache under the slot's member id, +0x10) and spawns a new one.
const int kSlotState = 0x00, kSlotWantedState = 0x04, kSlotWantedId = 0x14, kSlotLook = 0xD8, kSlotWantedLook = 0xDC;
const int kManagerReconcile = 0x1A8;
const int kManagerCache = 0x790;       // the members' builds kept while they have no character: a tree by member id
const int kManagerCacheRoot = 0x7B8;   // its root node (low bit: colour)
const uintptr_t kCacheErase = 0x14338C289;  // (cache, member id): removes that member's build
const uintptr_t kBuildStore = 0x14338D384;  // (cache, member id, creature): serializes the creature's build into the cache
const uintptr_t kCacheSlot = 0x14337EA35;   // (cache + 0x10, &member id): the entry's value, made when missing
const uintptr_t kArenaAllocate = 0x142FDE7E7;  // (arena, size, alignment)
const uintptr_t kBuildBigEndian = 0x142959898;  // byte: the cache's buffers are big-endian
struct CachedBuild {
    uint32_t size;
    uint32_t spare;
    char* buffer;
    uint64_t big_endian;
};
const int kBodies = 4;  // slots, by fixed index

// The member cache's entry for a key, or null (without making one). EASTL tree: header at manager
// +0x7A8 (root +0x10, low bit colour); node: right +0, left +8, key +0x18, value +0x20.
CachedBuild* find_cached(char* manager, uint32_t key) {
    char* node = (char*)(field<uintptr_t>(manager, kManagerCacheRoot) & ~(uintptr_t)1);
    for (int depth = 0; node && depth < 64; depth++) {
        int at = field<int>(node, 0x18);
        if ((int)key == at) return (CachedBuild*)(node + 0x20);
        node = (char*)(field<uintptr_t>(node, (int)key < at ? 8 : 0) & ~(uintptr_t)1);
    }
    return nullptr;
}

struct Body {
    bool wanted;       // the slot's character should be the guest's
    bool worn;         // it is
    bool leave;        // the guest left: make the companion again, at the next update
    bool leaving;      // that was asked
    uint32_t member;   // the companion whose slot it is
    uint32_t cache_id; // key of the guest character's build in the member cache
    int head_id;       // the face's head id on every client
    CustomCharacter character;
    GuestCharacter* own;  // its face
    char* build;          // its build (equipment, abilities, tactics, stats) as the member cache keeps one; null: none
    uint32_t build_size;
};
Body g_bodies[kBodies];
bool g_body_takes_companion_build = false;  // experiment (ANCHOR_BODY_BUILD=companion): the body gets the companion's build
bool g_body_build_from_file = false;        // experiment (ANCHOR_BODY_BUILD=file): the body gets anchor-build.bin

// Experiment: a build from anchor-build.bin next to the DLL (as ANCHOR_DUMP_BUILD writes one).
void load_debug_build(Body& body) {
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-build.bin", path);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD size = GetFileSize(file, nullptr), got = 0;
    char* data = size && size < (1 << 20) ? (char*)malloc(size) : nullptr;
    if (data && ReadFile(file, data, size, &got, nullptr) && got == size) {
        body.build = data;
        body.build_size = size;
        log_line("experiment: the guest's body will get the build in anchor-build.bin (%lu bytes)", size);
    } else {
        free(data);
    }
    CloseHandle(file);
}

// A creature's build, serialized the way the party keeps a member's (FB save archive): written to the
// member cache under a spare key, copied out, and removed. Call on the server's thread.
bool copy_build(char* party, void* creature, Blob& out) {
    const int key = 0x7777;
    ((void (*)(void*, int, void*))kBuildStore)(party + kManagerCache, key, creature);
    int id = key;
    CachedBuild* build = (CachedBuild*)((void* (*)(void*, int*))kCacheSlot)(party + kManagerCache + 0x10, &id);
    char* data = build && build->buffer && build->size && build->size <= kFaceMax ? (char*)malloc(build->size) : nullptr;
    if (data) memcpy(data, build->buffer, build->size);
    uint32_t size = data ? build->size : 0;
    ((bool (*)(void*, int))kCacheErase)(party + kManagerCache, key);
    if (!data) return false;
    free(out.data);
    out = {};
    out.data = data;
    out.size = size;
    out.ready = true;
    return true;
}

void* member_creature(char* party, uint32_t member) {
    Vector& slots = field<Vector>(party, kSlots);
    for (char* at = slots.begin; at + kSlotSize <= slots.end; at += kSlotSize)
        if (field<uint32_t>(at, kSlotId) == member && field<uint32_t>(at, kSlotState) == 3) return slot_character(at);
    return nullptr;
}

uint32_t build_key(const CustomCharacter& character) {
    return 0x4000 | (character.more[1] & 0x3FFF);  // far above every member id of the campaign
}

void ask_new_look(char* party, char* slot) {
    field<int>(slot, kSlotWantedLook) = field<int>(slot, kSlotLook) ^ 0x7F000000;
    field<uint8_t>(party, kManagerReconcile) = 1;
}

// Host: the character a guest brought, if its whole face came. Call with g_lock held.
GuestCharacter* brought_character(void* player, bool* coming) {
    void* connection = connection_of(player);
    if (coming) *coming = false;
    if (!connection) return nullptr;
    const sockaddr_in& peer = field<sockaddr_in>(connection, kConnectionPeer);
    GuestCharacter* guest = guest_character(peer);
    bool whole = guest && guest->face.ready && guest->build.ready;
    if (guest && coming) *coming = !whole;
    return whole && guest->face.size ? guest : nullptr;
}

enum GuestStage { kSwitching, kNoticing, kDone, kGaveUp, kReturned, kWaitingFace, kWaitingBody };

struct Guest {
    void* player;
    void* slot;  // the member it controls now
    void* ai;    // an AI player without a character, kept to take the guest's member when it leaves
    void* owned;            // the slot whose owner was made the guest, for the "member spawned" notices
    uint64_t owned_before;  // that slot's owner before
    GuestStage stage;
    int frames;  // in the current stage
    int body;    // fixed index of the slot that wears its own character, -1 none
    ULONGLONG playing_since;  // when it got its member (stage kDone)
    bool placed;              // its own character was put next to the host's
    bool dropped;             // its connection was closed by the host (it stopped answering)
};

Guest g_guests[8];
int g_guest_count = 0;
bool g_no_free_member_logged = false;
typedef void (*PartyUpdateFn)(void* self);
PartyUpdateFn g_party_update = nullptr;

Guest* find_guest(void* player) {
    for (int i = 0; i < g_guest_count; i++)
        if (g_guests[i].player == player) return &g_guests[i];
    return nullptr;
}

// The save's own character, the Inquisitor, is put together on each client from what the character
// creator chose, which comes with the save. A guest's game gets it from the host (see the side
// channel); one that did not, shows her with only her weapons and turns its camera upside down when
// it drives her, so such a guest gets only companions.
const uint32_t kInquisitorMember = 0;

bool has_save_character(void* player) {
    void* connection = connection_of(player);
    if (!connection) return false;
    const sockaddr_in& peer = field<sockaddr_in>(connection, kConnectionPeer);
    EnterCriticalSection(&g_lock);
    bool sent = false;
    for (int i = 0; i < g_sent_character_count && !sent; i++)
        sent = g_sent_character[i].sin_addr.s_addr == peer.sin_addr.s_addr && g_sent_character[i].sin_port == peer.sin_port;
    LeaveCriticalSection(&g_lock);
    return sent;
}

// A companion's slot driven by an AI player, or null.
void* free_member(char* party, void* player) {
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        if (field<uint32_t>(slot, 0) != 3 || field<uint32_t>(slot, 4) != 3 || field<void*>(slot, kSlotHuman)) continue;
        bool reserved = false;
        for (int i = 0; i < g_guest_count; i++)
            reserved |= g_guests[i].slot == slot && (g_guests[i].stage == kWaitingFace || g_guests[i].stage == kWaitingBody);
        int index = field<int>(slot, kSlotIndex);
        if (reserved || (index >= 0 && index < kBodies && (g_bodies[index].wanted || g_bodies[index].leaving))) continue;
        if (field<uint32_t>(slot, kSlotId) == kInquisitorMember && !has_save_character(player)) continue;
        void* character = slot_character(slot);
        void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
        if (driver && field<uint8_t>(driver, kPlayerIsAi)) return slot;
    }
    return nullptr;
}

bool is_player(void* player) {
    void* players = field<void*>(server_globals(), 0x60);
    if (!players || !player) return false;
    Vector& list = field<Vector>(players, kPlayerList);
    for (char* at = list.begin; at < list.end; at += 8)
        if (*(void**)at == player) return true;
    return false;
}

// The owner of each member slot, kept across a switch: the game's switch and the hand-over of a character
// can clear one, but who owns a member must not change when somebody else drives it.
struct Owners {
    uint64_t value[16];
    int count;
};

Owners save_owners(char* party) {
    Owners owners = {};
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end && owners.count < 16; slot += kSlotSize)
        owners.value[owners.count++] = field<uint64_t>(slot, kSlotOwner);
    return owners;
}

void restore_owners(char* party, const Owners& owners) {
    Vector& slots = field<Vector>(party, kSlots);
    int i = 0;
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end && i < owners.count; slot += kSlotSize, i++)
        if (field<uint64_t>(slot, kSlotOwner) != owners.value[i]) {
            log_line("party member %u lost its owner %llx: given back", field<uint32_t>(slot, kSlotId),
                     (unsigned long long)owners.value[i]);
            field<uint64_t>(slot, kSlotOwner) = owners.value[i];
        }
}

// Gives the guest's member back to the AI player that drove it, and forgets that the guest had it.
// Call on the server's thread, while the guest's player still exists.
void return_member(char* party, Guest& guest, const char* why) {
    drop_pairs(&field<Vector>(party, kSwitchQueue), (uint64_t)guest.player);
    drop_pairs(&field<Vector>(party, kSpawnNoticeQueue), (uint64_t)guest.player);
    Owners owners = save_owners(party);
    void* character = slot_character(guest.slot);
    bool had = character && field<void*>(guest.player, kPlayerCharacter) == character;
    if (had) ((void (*)(void*, void*))kSetCharacter)(guest.player, nullptr);
    // The member goes back when nobody drives it, also if the game already took it from the guest.
    bool given = false;
    if (character && !field<void*>(character, kCharacterPlayer) && guest.ai && is_player(guest.ai) &&
        !field<void*>(guest.ai, kPlayerCharacter)) {
        ((void (*)(void*, void*))kEnterCharacter)(guest.ai, character);
        drop_pointer(&field<Vector>(party, kSpareAis), guest.ai);
        given = true;
    }
    if (field<void*>(guest.slot, kSlotHuman) == guest.player) field<void*>(guest.slot, kSlotHuman) = nullptr;
    restore_owners(party, owners);
    if (guest.owned && field<uint64_t>(guest.owned, kSlotOwner) == field<uint64_t>(guest.player, kPlayerId))
        field<uint64_t>(guest.owned, kSlotOwner) = guest.owned_before;
    if (guest.body >= 0 && g_bodies[guest.body].wanted) {
        g_bodies[guest.body].wanted = false;
        g_bodies[guest.body].leave = true;
        log_line("party member %u (slot %d) will be itself again", g_bodies[guest.body].member, guest.body);
    }
    // The switch added the guest to the players the party tells about changes. The game takes a player
    // off that list when it removes the member it owns; the member is not removed here, so this does it.
    Vector& notified = field<Vector>(party, kNotified);
    int listed = 0;
    for (char* at = notified.begin; at < notified.end; at += 8) listed += *(void**)at == guest.player;
    drop_pointer(&notified, guest.player);
    log_line("guest player %p %s: party member %u %s%s", guest.player, why, field<uint32_t>(guest.slot, kSlotId),
             given ? "goes back to its AI" : had ? "is left without a driver" : "was not driven by it",
             listed ? "; taken off the party's player list" : "");
    guest.stage = kReturned;
}

// Gives a guest the member of its slot (the slot's character, driven by an AI player until now).
void give_member(char* party, Guest& guest) {
    void* player = guest.player;
    void* slot = guest.slot;
    guest.frames = 0;
    void* character = slot_character(slot);
    void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
    // A slot's character made again while the guest's player has none may be given to that player by
    // the game itself, as it spawns it.
    bool already = driver == player && field<void*>(player, kPlayerCharacter) == character;
    void* ai = already ? nullptr : driver;
    if (!character || (!already && (!ai || !field<uint8_t>(ai, kPlayerIsAi)))) {
        log_line("guest player %p: party member %u has no character driven by the AI: nothing given", player, field<uint32_t>(slot, kSlotId));
        guest.stage = kGaveUp;
        return;
    }
    // The notices about this member carry its owner: the guest's client takes it as its own.
    guest.owned = slot;
    guest.owned_before = field<uint64_t>(slot, kSlotOwner);
    field<uint64_t>(slot, kSlotOwner) = field<uint64_t>(player, kPlayerId);
    void* connection = connection_of(player);
    if (connection) send_party_state(party, player, connection);
    ((void (*)(void*, int))kSetTeam)(player, field<int>(character, kCharacterTeam));
    bool given = already || ((bool (*)(void*, void*, void*, bool))kAssignMember)(party, player, slot, true);
    // The AI player was put aside to be deleted in the next update; it is kept, to take the member
    // back when the guest leaves.
    if (ai) drop_pointer(&field<Vector>(party, kSpareAis), ai);
    guest.ai = ai;
    if (given && !holds_pair(&field<Vector>(party, kSpawnNoticeQueue), (uint64_t)player, (uint64_t)slot))
        ((void (*)(void*, void*))kQueueSpawnNotices)(party, player);
    guest.stage = given ? kNoticing : kGaveUp;
    log_line("guest player %p %s party member %u (slot %u); its team is now %d", player, given ? "controls" : "could not be given",
             field<uint32_t>(slot, kSlotId), field<uint32_t>(slot, kSlotIndex), field<int>(player, kPlayerTeam));
}

void party_before(char* party) {
    void* players = field<void*>(server_globals(), 0x60);
    if (!players) return;
    void* host = ((void* (*)(void*))kFirstHuman)(players);
    Vector& list = field<Vector>(players, kPlayerList);
    // A guest whose game stopped sending: its member goes back to the AI. Its player stays without
    // one: a copy of the game that connects again from the same address gets a new player (the
    // server then deletes the old one), so a packet from that address says nothing about the old one.
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.stage == kReturned || guest.stage == kGaveUp) continue;
        void* connection = is_player(guest.player) ? connection_of(guest.player) : nullptr;
        ULONGLONG silent = connection ? silent_for(field<sockaddr_in>(connection, kConnectionPeer)) : kGuestSilence;
        if (silent >= kGuestSilence) return_member(party, guest, "stopped answering");
    }
    // The server keeps the connection of a guest whose game died, sending to it for hours, and a host
    // that then changes regions or loads a save waits for that connection forever on the loading
    // screen. A few seconds after its member went back, the host closes it the way the server closes
    // every connection when it shuts down: the player is marked as leaving, and the connection is taken
    // off the list and destroyed.
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.dropped || (guest.stage != kReturned && guest.stage != kGaveUp)) continue;
        void* connection = is_player(guest.player) ? connection_of(guest.player) : nullptr;
        if (!connection || silent_for(field<sockaddr_in>(connection, kConnectionPeer)) < kGuestSilence + 5000) continue;
        void* manager = field<void*>(connection, kConnectionManager);
        if (!manager) continue;
        guest.dropped = true;
        log_line("guest player %p: its connection is closed, as its game stopped answering", guest.player);
        ((void (*)(void*))kPlayerLeaving)(guest.player);
        ((void (*)(void*, void*, int, const char*))kCloseConnection)(manager, connection, 0, "The guest stopped answering");
    }
    // Forget guests that left.
    for (int i = 0; i < g_guest_count;) {
        bool present = false;
        for (char* at = list.begin; at < list.end; at += 8) present |= *(void**)at == g_guests[i].player;
        if (present) {
            i++;
            continue;
        }
        log_line("guest player %p left", g_guests[i].player);
        g_guests[i] = g_guests[--g_guest_count];
    }
    for (char* at = list.begin; at < list.end; at += 8) {
        void* player = *(void**)at;
        if (!player || player == host || field<uint8_t>(player, kPlayerIsAi) || !field<uint8_t>(player, kPlayerEntered) ||
            field<void*>(player, kPlayerCharacter) || find_guest(player))
            continue;
        if (g_guest_count == (int)(sizeof g_guests / sizeof g_guests[0])) return;
        void* slot = free_member(party, player);
        if (!slot) {
            if (!g_no_free_member_logged) log_line("guest player %p entered, but no companion is free for it", player);
            g_no_free_member_logged = true;
            continue;
        }
        Guest& guest = g_guests[g_guest_count++];
        guest = {player, slot, nullptr, nullptr, 0, kWaitingFace, 0, -1, 0, false, false};
        log_line("guest player %p entered: it gets party member %u's slot (%u)", player, field<uint32_t>(slot, kSlotId),
                 field<uint32_t>(slot, kSlotIndex));
    }
    // A guest that brought its own character gets it, in the slot it was given, once its face came and
    // the slot's character was made again; one without gets the companion.
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.stage == kWaitingFace) {
            bool coming;
            EnterCriticalSection(&g_lock);
            GuestCharacter* own = brought_character(guest.player, &coming);
            LeaveCriticalSection(&g_lock);
            int index = field<int>(guest.slot, kSlotIndex);
            if (own && index >= 0 && index < kBodies) {
                Body& body = g_bodies[index];
                body = {};
                body.wanted = true;
                body.member = field<uint32_t>(guest.slot, kSlotId);
                body.cache_id = build_key(own->character);
                body.head_id = 1 + index;
                body.character = own->character;
                body.own = own;
                if (g_body_build_from_file) {
                    load_debug_build(body);
                } else if (own->build.size && (body.build = (char*)malloc(own->build.size))) {
                    // The guest character's own build (see capture_my_build), or the one this host kept.
                    memcpy(body.build, own->build.data, own->build.size);
                    body.build_size = own->build.size;
                }
                guest.body = index;
                guest.stage = kWaitingBody;
                guest.frames = 0;
                ask_new_look(party, (char*)guest.slot);
                log_line("guest player %p plays its own character %s: party member %u's slot is made for it", guest.player,
                         own->character.name, body.member);
            } else if (!coming || guest.frames > 30 * 60) {
                if (coming) log_line("guest player %p: its character's face did not come in time", guest.player);
                give_member(party, guest);
            }
        } else if (guest.stage == kWaitingBody) {
            Body& body = g_bodies[guest.body];
            void* character = slot_character(guest.slot);
            void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
            bool ready = body.worn && field<uint32_t>(guest.slot, kSlotState) == 3 && driver &&
                         (field<uint8_t>(driver, kPlayerIsAi) || driver == guest.player);
            if (ready || guest.frames > 30 * 60) {
                if (!ready) log_line("guest player %p: its character was not made in time", guest.player);
                give_member(party, guest);
            }
        }
    }
}

// Switching members. Each player asks for a member with PartyManagerRequestPartyMemberSwitchMessage; the
// party manager queues {player, slot index} and the game's own switch carries the queue out: the player
// takes the member, the member's AI driver takes the player's old one, and nobody gets a member that
// another human drives. But it also makes the new member the leader (the one the companions follow) and
// tells every player that it is now selected, which moves every player's camera to it. So the DLL
// carries out the queue one request at a time before the game's update does: it refuses a member that
// another human drives, tells only the player who asked, and after a guest's switch gives the
// leadership back, so that the companions keep following the host.
void switch_members(char* party, void* host) {
    Vector& queue = field<Vector>(party, kSwitchQueue);
    struct Request {
        void* player;
        uint64_t index;
    } requests[16];
    int count = (int)((queue.end - queue.begin) / sizeof(Request));
    if (count <= 0) return;
    if (count > 16) count = 16;
    memcpy(requests, queue.begin, count * sizeof(Request));
    queue.end = queue.begin;
    Vector& slots = field<Vector>(party, kSlots);
    uint32_t slot_count = (uint32_t)((slots.end - slots.begin) / kSlotSize);
    for (int i = 0; i < count; i++) {
        void* player = requests[i].player;
        uint32_t index = (uint32_t)requests[i].index;
        if (!is_player(player) || index >= slot_count) continue;
        char* slot = slots.begin + index * kSlotSize;
        uint32_t member = field<uint32_t>(slot, kSlotId);
        void* character = slot_character(slot);
        void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
        const char* who = player == host ? "the host" : "a guest";
        if (driver && driver != player && !field<uint8_t>(driver, kPlayerIsAi)) {
            log_line("%s asked for party member %u, which %s controls: refused", who, member,
                     driver == host ? "the host" : "a guest");
            continue;
        }
        Guest* guest = find_guest(player);
        if (guest && guest->stage != kDone) continue;  // not playing yet, or its member went back
        if (guest && member == kInquisitorMember && !has_save_character(player)) {
            log_line("a guest asked for the Inquisitor: refused, its game did not get her appearance");
            continue;
        }
        void* before = field<void*>(player, kPlayerCharacter);
        void* leader = field<void*>(party, kLeader);
        memcpy(queue.begin, &requests[i], sizeof(Request));
        queue.end = queue.begin + sizeof(Request);
        // "Member selected" goes to the notified players: for this call, the one who asked.
        Vector& notified = field<Vector>(party, kNotified);
        Vector saved = notified;
        void* only[1] = {player};
        notified = {(char*)only, (char*)(only + 1), (char*)(only + 1)};
        Owners owners = save_owners(party);
        ((void (*)(void*))kRunSwitches)(party);
        restore_owners(party, owners);
        notified = saved;
        queue.end = queue.begin;
        if (!character || field<void*>(player, kPlayerCharacter) != character || before == character) {
            log_line("%s asked for party member %u: the game did not switch", who, member);
            continue;
        }
        if (guest) {
            field<void*>(party, kLeader) = leader;
            log_line("guest player %p switched from party member %u to %u", player, field<uint32_t>(guest->slot, kSlotId), member);
            guest->slot = slot;
        } else {
            log_line("%s switched to party member %u", who, member);
        }
    }
}

void party_after(char* party) {
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        guest.frames++;
        if (guest.stage == kNoticing) {
            if (holds_pair(&field<Vector>(party, kSpawnNoticeQueue), (uint64_t)guest.player, (uint64_t)guest.slot)) continue;
            void* connection = connection_of(guest.player);
            if (connection) {
                send_selected(connection, false, field<uint32_t>(guest.slot, kSlotId));
                send_fade_in(connection, 1.0f);
            }
            log_line("guest player %p was told which member is its own%s", guest.player,
                     connection ? ", and to fade the game in" : ", but it has no connection");
            guest.stage = kDone;
            guest.playing_since = GetTickCount64();
        }
    }
}

// A component of characters writes, for each client, one bit: "this client drives the character".
// It finds the client of the character's driver without checking that there is one, which holds
// in single player, where only the host's client ever connects. Once a character went from a
// human (a guest, or the host after switching characters) to an AI player, the next client to
// connect makes the host crash there (null + 0x24A0). For a driver without a client, the guard sets
// for that one call the component's own "driven by the AI" flag, with which it writes 0 there.
const uintptr_t kDrivenByMethods = 0x141DED0B8;
const uintptr_t kDrivenByWrite = 0x1431E036B;  // entry 5: void(component, stream, connection written to)
const int kDrivenBySlot = 5;
typedef void (*DrivenByWriteFn)(void* component, void* stream, void* connection);
DrivenByWriteFn g_driven_by_write = nullptr;
int g_driven_by_guarded = 0;
int g_driven_by_logged = 0;

void driven_by_write_hook(void* component, void* stream, void* connection) {
    uint8_t& ai_driven = field<uint8_t>(component, -8);  // when set, the component writes 0 without looking
    if (!ai_driven) {
        void** reference = field<void**>(component, -0x190);
        void* entity = reference ? *reference : nullptr;
        void* driver = entity ? field<void*>(entity, kCharacterPlayer) : nullptr;
        if (!driver || !connection_of(driver)) {
            if (g_driven_by_guarded++ < 3) log_line("a character's driver %p has no client: written as not driven by this one", driver);
            ai_driven = 1;
            g_driven_by_write(component, stream, connection);
            ai_driven = 0;
            return;
        }
        if (g_trace && g_driven_by_logged < 40) {
            // Diagnostics: the bit "this client drives it", as the writer works it out, per connection.
            void* own = connection_of(driver);
            void* mark = own ? field<void*>(own, 0x24A0) : nullptr;
            g_driven_by_logged++;
            log_line("driven-by bit: character %p, driver %p (ai %d), written to %p; driver's connection %p, its +0x24A0 %p: bit %d",
                     entity, driver, (int)field<uint8_t>(driver, kPlayerIsAi), connection, own, mark, (int)(mark == connection));
        }
    }
    g_driven_by_write(component, stream, connection);
}

typedef uintptr_t (*PartyHandlerFn)(void* self, void* message);
PartyHandlerFn g_party_handler = nullptr;

void* connection_player(void* connection) { return field<void*>(connection, kConnectionPlayer); }

bool is_guest_player(void* player) {
    void* players = server_globals() ? field<void*>(server_globals(), 0x60) : nullptr;
    void* host = players ? ((void* (*)(void*))kFirstHuman)(players) : nullptr;
    return player && host && player != host && is_player(player) && !field<uint8_t>(player, kPlayerIsAi);
}

// A guest's player is about to be destroyed (its client disconnected). The party manager would then
// remove from the party the member whose owner is that player, so the member goes back first.
int g_party_messages_logged = 0;

uintptr_t party_handler_hook(void* self, void* message) {
    // Diagnostics: every message but ServerPlayerTickMessage (each player's, every second), with the
    // player (+0x28 for ServerPlayer messages), whether it is an AI, its character, and the spare AIs.
    if (g_trace && field<uint32_t>(message, 0xC) != 0x742F39AD && g_party_messages_logged < 2000) {
        g_party_messages_logged++;
        char* party = (char*)self - kPartyHandlerOffset;
        Vector& spares = field<Vector>(party, kSpareAis);
        void* player = field<void*>(message, 0x28);
        bool is_player_message = field<uint32_t>(message, 8) == 0xF3C93DD3 && player && is_player(player);
        log_line("server party message %08x/%08x: +28 %p%s character %p +40 %08x +44 %08x +48 %08x; %d spare AIs", field<uint32_t>(message, 8),
                 field<uint32_t>(message, 0xC), player, is_player_message ? (field<uint8_t>(player, kPlayerIsAi) ? " (AI)" : " (human)") : "",
                 is_player_message ? field<void*>(player, kPlayerCharacter) : nullptr, field<uint32_t>(message, 0x40),
                 field<uint32_t>(message, 0x44), field<uint32_t>(message, 0x48), (int)((spares.end - spares.begin) / 8));
    }
    // A switch request carries only the member. The game queues it for the human who controls the
    // leader, which in single player is the one player there is. The player who asked is the one of
    // the connection the message came from.
    if (field<uint32_t>(message, 8) == kPartyCategory && field<uint32_t>(message, 0xC) == kRequestSwitch) {
        Vector& queue = field<Vector>((char*)self - kPartyHandlerOffset, kSwitchQueue);
        ptrdiff_t before = queue.end - queue.begin;
        uintptr_t result = g_party_handler(self, message);
        if (queue.end - queue.begin > before) {
            void* connection = field<void*>(message, kMessageConnection);
            void* sender = connection ? field<void*>(connection, kConnectionPlayer) : nullptr;
            if (sender && is_player(sender))
                *(void**)(queue.end - 16) = sender;
            else
                queue.end -= 16;
        }
        return result;
    }
    if (field<uint32_t>(message, 8) == kServerPlayerCategory && field<uint32_t>(message, 0xC) == kServerPlayerDestroy) {
        void* player = field<void*>(message, 0x28);
        Guest* guest = player ? find_guest(player) : nullptr;
        if (guest) {
            if (guest->stage != kReturned) return_member((char*)self - kPartyHandlerOffset, *guest, "left the game");
            *guest = g_guests[--g_guest_count];
        }
    }
    return g_party_handler(self, message);
}

// A slot whose guest left is made again as its companion: for the one update in which the party takes
// the guest's character away, the slot's member id is the guest character's build key, so that its
// build is kept under that key (the different member id is also what makes the party do it).
void bodies_before_update(char* party, char** leaving) {
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        int index = field<int>(slot, kSlotIndex);
        if (index < 0 || index >= kBodies || !g_bodies[index].leave) continue;
        Body& body = g_bodies[index];
        body.leave = false;
        if (field<uint32_t>(slot, kSlotId) != body.member || field<uint32_t>(slot, kSlotState) != 3) {
            log_line("party member %u (slot %d) cannot be made itself again now: state %u", body.member, index, field<uint32_t>(slot, kSlotState));
            memset(&body, 0, sizeof body);
            continue;
        }
        body.leaving = true;
        field<uint32_t>(slot, kSlotId) = body.cache_id;
        field<uint8_t>(party, kManagerReconcile) = 1;
        leaving[index] = slot;
    }
}

// Host: a guest character's build as it is now in this campaign (level, experience, abilities, what it
// wears), kept with the character on disk, so that it comes back with it next time.
void keep_body_build(Body& body, const char* data, uint32_t size, const char* when) {
    if (!data || !size || size > kFaceMax) return;
    EnterCriticalSection(&g_lock);
    GuestCharacter* own = body.own;
    bool changed = false;
    if (own && same_character(own->character, body.character) && own->face.ready) {
        changed = own->build.size != size || !own->build.data || memcmp(own->build.data, data, size) != 0;
        char* copy = changed ? (char*)malloc(size) : nullptr;
        if (copy) {
            memcpy(copy, data, size);
            free(own->build.data);
            own->build.data = copy;
            own->build.size = size;
            own->build.ready = true;
            store_guest_character(*own);
        }
    }
    LeaveCriticalSection(&g_lock);
    if (changed) log_line("%s's build (%u bytes) kept %s", body.character.name, size, when);
}

void bodies_after_update(char* party, char** leaving) {
    for (int i = 0; i < kBodies; i++) {
        if (!leaving[i]) continue;
        if (field<uint32_t>(leaving[i], kSlotId) == g_bodies[i].cache_id) field<uint32_t>(leaving[i], kSlotId) = g_bodies[i].member;
        // The guest character's build was kept under its key: it stays in the member cache, so that the
        // host's saves carry it, and goes to the guest's file too.
        CachedBuild* build = find_cached(party, g_bodies[i].cache_id);
        if (build && build->buffer) keep_body_build(g_bodies[i], build->buffer, build->size, "as the guest left");
    }
}

// Host: every minute, the build of each guest character in the party, kept the same way, so that a
// host that quits or crashes loses at most a minute of it.
ULONGLONG g_bodies_kept = 0;

// Host: a save made while a guest's character wore a companion's slot records that slot's character as
// made from the Inquisitor's blueprint (its spawner keeps the blueprint it last used, and a loaded
// save spawns from it without asking the party again). Loaded, the companion comes back with its own
// build on the Inquisitor's body. The character's data (+0x30) names the party member its blueprint
// is for (+0x140): a companion's slot whose character is not its own is made again, which asks the
// party for the blueprint. At most twice for a slot in five minutes, should the names ever differ.
const int kCreatureData = 0x30;
const int kDataPartyMember = 0x140;
ULONGLONG g_repaired_at[kBodies];
int g_repairs[kBodies];

void repair_companions(char* party) {
    ULONGLONG now = GetTickCount64();
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        int index = field<int>(slot, kSlotIndex);
        uint32_t member = field<uint32_t>(slot, kSlotId);
        if (index < 0 || index >= kBodies || member == kInquisitorMember || member == 0xFFFFFFFF) continue;
        if (field<uint32_t>(slot, kSlotState) != 3 || g_bodies[index].wanted || g_bodies[index].leaving) continue;
        char* creature = (char*)slot_character(slot);
        char* data = creature ? field<char*>(creature, kCreatureData) : nullptr;
        if (!data || field<uint32_t>(data, kDataPartyMember) == member) continue;
        if (now < g_repaired_at[index] + 300000 && g_repairs[index] >= 2) continue;
        if (now >= g_repaired_at[index] + 300000) g_repairs[index] = 0;
        if (now < g_repaired_at[index] + 10000) continue;  // the last one is still being made
        g_repaired_at[index] = now;
        g_repairs[index]++;
        log_line("party member %u (slot %d) came back as another member's character (%u): it is made again", member, index,
                 field<uint32_t>(data, kDataPartyMember));
        ask_new_look(party, slot);
    }
}

// Host: every 5 seconds, each guest character's build is put in the member cache under its own key
// (in place of the one there), so that a save of the host, whenever it comes, carries it as it is.
ULONGLONG g_bodies_cached = 0;

void cache_bodies(char* party) {
    ULONGLONG now = GetTickCount64();
    if (now < g_bodies_cached + 5000) return;
    g_bodies_cached = now;
    for (int i = 0; i < kBodies; i++) {
        Body& body = g_bodies[i];
        if (!body.wanted || !body.worn || body.leave || body.leaving) continue;
        void* creature = member_creature(party, body.member);
        if (!creature) continue;
        ((bool (*)(void*, int))kCacheErase)(party + kManagerCache, (int)body.cache_id);
        ((void (*)(void*, int, void*))kBuildStore)(party + kManagerCache, (int)body.cache_id, creature);
    }
}

void keep_bodies(char* party) {
    cache_bodies(party);
    ULONGLONG now = GetTickCount64();
    if (now < g_bodies_kept + 60000) return;
    g_bodies_kept = now;
    for (int i = 0; i < kBodies; i++) {
        Body& body = g_bodies[i];
        if (!body.wanted || !body.worn || body.leave || body.leaving) continue;
        void* creature = member_creature(party, body.member);
        Blob build = {};
        if (creature && copy_build(party, creature, build)) keep_body_build(body, build.data, build.size, "while playing");
        free(build.data);
    }
}

// Host: tells every guest, every two seconds, which slots wear guests' characters.
ULONGLONG g_wears_sent = 0;

void announce_bodies() {
    ULONGLONG now = GetTickCount64();
    if (now < g_wears_sent + 2000) return;
    g_wears_sent = now;
    char datagram[9 + sizeof(Wears)];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kWears;
    Wears wears = {};
    for (int i = 0; i < kBodies; i++) {
        if (!g_bodies[i].worn || !g_bodies[i].wanted) continue;
        WornFace& face = wears.faces[wears.count++];
        face.index = i;
        face.head_id = g_bodies[i].head_id;
        memcpy(face.character, g_bodies[i].character.more + 1, sizeof face.character);
    }
    memcpy(datagram + 9, &wears, sizeof wears);
    for (int i = 0; i < g_guest_count; i++) {
        if (g_guests[i].stage == kReturned) continue;
        void* connection = connection_of(g_guests[i].player);
        if (!connection) continue;
        sockaddr_in peer = field<sockaddr_in>(connection, kConnectionPeer);
        EnterCriticalSection(&g_lock);
        SOCKET udp = find_twin(g_port);
        if (udp != INVALID_SOCKET) sendto(udp, datagram, sizeof datagram, 0, (const sockaddr*)&peer, sizeof peer);
        LeaveCriticalSection(&g_lock);
    }
}

// Experiment (ANCHOR_RESPAWN_COMPANIONS=1): 10 seconds after a guest plays, the companions the AI
// drives are made again, to see whether a character made while the guest is in shows up moving on the
// other player's screen when a human drives it.
bool guests_playing();
bool g_respawn_companions = false;
ULONGLONG g_respawn_companions_at = 0;

void respawn_companions(char* party) {
    if (!g_respawn_companions || g_respawn_companions_at == 1) return;
    if (!guests_playing()) return;
    ULONGLONG now = GetTickCount64();
    if (!g_respawn_companions_at) g_respawn_companions_at = now + 10000;
    if (now < g_respawn_companions_at) return;
    g_respawn_companions_at = 1;
    Vector& slots = field<Vector>(party, kSlots);
    for (char* slot = slots.begin; slot + kSlotSize <= slots.end; slot += kSlotSize) {
        int index = field<int>(slot, kSlotIndex);
        if (index < 0 || index >= kBodies || g_bodies[index].wanted || field<uint32_t>(slot, kSlotState) != 3) continue;
        void* character = slot_character(slot);
        void* driver = character ? field<void*>(character, kCharacterPlayer) : nullptr;
        if (!driver || !field<uint8_t>(driver, kPlayerIsAi)) continue;
        ask_new_look(party, slot);
        log_line("experiment: party member %u (slot %d) is made again", field<uint32_t>(slot, kSlotId), index);
    }
}

// Experiment (ANCHOR_RESPAWN_HOST=1): 5 seconds after a guest plays, the host's own character is made
// again and given back to the host, to see whether the guest then sees it move.
bool g_respawn_host = false;
int g_respawn_host_stage = 0;  // 0 waiting, 1 asked, 2 given back
ULONGLONG g_respawn_host_at = 0;
void* g_respawn_host_old = nullptr;

void respawn_host_character(char* party) {
    if (!g_respawn_host || g_respawn_host_stage == 2 || !guests_playing()) return;
    void* players = field<void*>(server_globals(), 0x60);
    void* host = players ? ((void* (*)(void*))kFirstHuman)(players) : nullptr;
    Vector& slots = field<Vector>(party, kSlots);
    char* slot = nullptr;
    for (char* at = slots.begin; at + kSlotSize <= slots.end && !slot; at += kSlotSize)
        if (field<uint32_t>(at, kSlotId) == kInquisitorMember) slot = at;
    if (!host || !slot) return;
    ULONGLONG now = GetTickCount64();
    void* character = slot_character(slot);
    if (g_respawn_host_stage == 0) {
        if (!g_respawn_host_at) g_respawn_host_at = now + 5000;
        if (now < g_respawn_host_at || field<uint32_t>(slot, kSlotState) != 3) return;
        g_respawn_host_old = character;
        g_respawn_host_stage = 1;
        ask_new_look(party, slot);
        log_line("experiment: the host's character is made again");
        return;
    }
    if (field<uint32_t>(slot, kSlotState) != 3 || !character || character == g_respawn_host_old) return;
    void* driver = field<void*>(character, kCharacterPlayer);
    log_line("experiment: the host's new character %p is driven by %p (%s)", character, driver,
             driver == host ? "the host" : driver && field<uint8_t>(driver, kPlayerIsAi) ? "the AI" : "someone else");
    if (driver != host) {
        bool given = ((bool (*)(void*, void*, void*, bool))kAssignMember)(party, host, slot, true);
        log_line("experiment: given back to the host: %s", given ? "yes" : "no");
    }
    void* connection = connection_of(host);
    send_selected(connection, true, kInquisitorMember);
    g_respawn_host_stage = 2;
}


// Guest: the build of the character it makes, taken in its own game once the character has its name
// (see keep_new_character), from the party's Inquisitor: the class's starting equipment, abilities and
// stats, which a body made from the Inquisitor's blueprint on the host's server does not get by itself.
enum BuildStage { kBuildIdle, kBuildWanted, kBuildTaken };
BuildStage g_build_stage = kBuildIdle;  // with g_lock
Blob g_new_build;                       // with g_lock
// Diagnostics (ANCHOR_BUILD_PROBE=1, guest): while a character is made, the Inquisitor's build every
// 5 seconds, written next to the DLL as anchor-probe-<seconds>.bin whenever its size changes.
bool g_build_probe = false;
ULONGLONG g_probe_start = 0, g_probe_next = 0;
uint32_t g_probe_size = 0;
bool g_creating = false;  // a new game's character is being made in this game

void capture_my_build(char* party) {
    if (g_host) return;
    ULONGLONG now = GetTickCount64();
    if (g_build_probe && g_creating && now >= g_probe_next) {
        if (!g_probe_start) g_probe_start = now;
        g_probe_next = now + 5000;
        void* creature = member_creature(party, kInquisitorMember);
        Blob build = {};
        if (creature && copy_build(party, creature, build) && build.size != g_probe_size) {
            g_probe_size = build.size;
            wchar_t name[48], path[MAX_PATH];
            swprintf(name, 48, L"anchor-probe-%03u.bin", (unsigned)((now - g_probe_start) / 1000));
            beside_dll(name, path);
            write_whole(path, build.data, build.size);
            log_line("probe: the Inquisitor's build is %u bytes now (%ls)", build.size, name);
        } else if (!creature) {
            log_line("probe: no Inquisitor in the party");
        }
        free(build.data);
    }
    EnterCriticalSection(&g_lock);
    bool wanted = g_build_stage == kBuildWanted;
    LeaveCriticalSection(&g_lock);
    if (!wanted) return;
    void* creature = member_creature(party, kInquisitorMember);
    Blob build = {};
    if (!creature || !copy_build(party, creature, build)) return;
    EnterCriticalSection(&g_lock);
    free(g_new_build.data);
    g_new_build = build;
    g_build_stage = kBuildTaken;
    LeaveCriticalSection(&g_lock);
}

// Experiment (ANCHOR_DUMP_BUILD=1): 10 seconds after the party is in, the Inquisitor's build is
// written to anchor-build.bin next to the DLL.
bool g_dump_build = false;
ULONGLONG g_dump_build_at = 0;

void dump_build(char* party) {
    if (!g_dump_build || g_dump_build_at == 1) return;
    ULONGLONG now = GetTickCount64();
    if (!g_have_character) return;  // a save is loaded
    if (!g_dump_build_at) {
        g_dump_build_at = now + 10000;
        log_line("experiment: the Inquisitor's build is dumped in 10 seconds");
    }
    if (now < g_dump_build_at) return;
    g_dump_build_at = 1;
    void* creature = member_creature(party, kInquisitorMember);
    Blob build = {};
    if (!creature || !copy_build(party, creature, build)) {
        log_line("experiment: no Inquisitor in the party to dump");
        g_dump_build_at = 0;
        return;
    }
    log_line("experiment: the Inquisitor's build: %u bytes", build.size);
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-build.bin", path);
    write_whole(path, build.data, build.size);
    free(build.data);
}

void place_guests();
void repair_companions(char* party);

void paperdoll_screens_update();
void watch_paperdoll_step(const char* step);

void build_backpack();
void build_journal();
void note_body_members();

void party_update_hook(void* self) {
    char* party = (char*)self - kPartyUpdateOffset;
    if (!g_host) {
        // A guest's own game, while it makes a character (a joined guest's server is not running).
        capture_my_build(party);
        g_party_update(self);
        return;
    }
    // A level is up (not the main menu), and not the one whose server is being stopped.
    if (member_creature(party, kInquisitorMember) && GetTickCount64() > g_server_stopped_at + 3000) g_party_alive_at = GetTickCount64();
    watch_paperdoll_step("between party updates");
    dump_build(party);
    respawn_companions(party);
    watch_paperdoll_step("respawn_companions");
    respawn_host_character(party);
    watch_paperdoll_step("respawn_host_character");
    party_before(party);
    watch_paperdoll_step("party_before");
    void* players = field<void*>(server_globals(), 0x60);
    if (players) switch_members(party, ((void* (*)(void*))kFirstHuman)(players));
    watch_paperdoll_step("switch_members");
    char* leaving[kBodies] = {};
    bodies_before_update(party, leaving);
    watch_paperdoll_step("bodies_before_update");
    g_party_update(self);
    build_backpack();
    watch_paperdoll_step("the game's party update");
    bodies_after_update(party, leaving);
    keep_bodies(party);
    note_body_members();
    watch_paperdoll_step("bodies_after_update/keep_bodies");
    party_after(party);
    watch_paperdoll_step("party_after");
    place_guests();
    repair_companions(party);
    watch_paperdoll_step("place_guests/repair_companions");
    announce_bodies();
    paperdoll_screens_update();
    watch_paperdoll_step("announce_bodies/paperdoll_screens_update");
}

// The level's party spawners (ServerBWPartyCharacterSpawnerEntity) make the members' characters. On
// "query" one asks the party manager for its slot's member and, for the Inquisitor (member 0) only, the
// character creator's class, gender and race (from the server's creator holder at manager +0x818), and
// publishes them to the graph, whose blueprint query picks the character's blueprint from them; on
// "spawn" it makes the character, on "spawned" it gives it to the slot (and the slot's member's build,
// from the party's member cache, to the character). A slot that wears a guest's body (see Body) is
// queried as if it were the Inquisitor's with the guest's choices, which picks the Inquisitor's blueprint
// for them, and is given the build kept under the guest character's own cache key.
const uintptr_t kSpawnerMethods = 0x141E450E0;
const int kSpawnerEventSlot = 5;
const uintptr_t kSpawnerEvent = 0x143366F08;
const uint32_t kSpawnerQuery = 0x99E9ED88, kSpawnerSpawn = 0x0DC320DE, kSpawnerSpawned = 0xC2311CDE, kSpawnerUnspawn = 0x4AFB2385;
const uintptr_t kPartyManager = 0x14339BB64;    // the server's party manager
const uintptr_t kSlotByIndex = 0x14339C432;     // (manager, fixed index): its slot or null
const uintptr_t kPropertyOf = 0x144B1C0AA;      // (entity data): its FixedIndex property
const uintptr_t kPropertyValue = 0x142FF03A4;   // (property, type): pointer to the value
const uintptr_t kInt32Type = 0x142CEE758;
const int kManagerCreatorHolder = 0x818;
typedef uintptr_t (*EntityEventFn2)(void* entity, void* event);
EntityEventFn2 g_spawner_event = nullptr;
int g_spawner_logged = 0;

// As the handler does: an evaluation context from the entity's graph (+0x20), then the FixedIndex
// property of its data (+0x28) in that context.
const uintptr_t kPropertyContext = 0x14395BFD4;  // (graph, out 24-byte context)
int spawner_fixed_index(void* entity) {
    void* graph = field<void*>(entity, 0x20);
    void* data = field<void*>(entity, 0x28);
    if (!graph || !data) return -1;
    alignas(16) uint64_t context[4] = {};
    ((void (*)(void*, void*))kPropertyContext)(graph, context);
    alignas(16) uint64_t property[2] = {};
    void* got = ((void* (*)(void*, void*, void*))kPropertyOf)(data, property, context);
    int* value = got ? ((int* (*)(void*, void*))kPropertyValue)(got, (void*)kInt32Type) : nullptr;
    return value ? *value : -1;
}

int spawner_output(void* entity, int offset) {
    void** cell = field<void**>(entity, offset);
    uintptr_t value = cell ? (uintptr_t)*cell & ~(uintptr_t)3 : 0;
    return value ? *(int*)value : -99;
}

uintptr_t spawner_event_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    bool known = id == kSpawnerQuery || id == kSpawnerSpawn || id == kSpawnerSpawned || id == kSpawnerUnspawn;
    if (!known) return g_spawner_event(entity, event);
    int index = spawner_fixed_index(entity);
    char* manager = (char*)((void* (*)())kPartyManager)();
    char* slot = manager && index >= 0 ? (char*)((void* (*)(void*, int))kSlotByIndex)(manager, index) : nullptr;
    int member = slot ? field<int>(slot, kSlotId) : -1;
    Body* body = slot && index < kBodies && (g_bodies[index].wanted || g_bodies[index].leaving) ? &g_bodies[index] : nullptr;
    char* holder = manager ? field<char*>(manager, kManagerCreatorHolder) : nullptr;
    bool as_guest = body && body->wanted && id == kSpawnerQuery && holder;
    bool own_build = body && body->wanted && id == kSpawnerSpawned && !g_body_takes_companion_build;
    int saved[3] = {};
    if (as_guest) {
        saved[0] = field<int>(holder, 0x08), saved[1] = field<int>(holder, 0x14), saved[2] = field<int>(holder, 0x18);
        field<int>(slot, kSlotId) = (int)kInquisitorMember;
        field<int>(holder, 0x08) = (int)body->character.values[0];
        field<int>(holder, 0x14) = (int)body->character.values[3];
        field<int>(holder, 0x18) = (int)body->character.values[4];
    }
    // Registering the new character looks up, applies and removes the build that the member cache keeps
    // for the slot's member. The guest character's build, when there is one, is put there for that
    // moment, and the companion's own build given back after; without one, the tree looks empty, and
    // the character keeps what its blueprint gives it.
    CachedBuild companion = {};
    bool swapped = false;
    // The guest character's build as the host's campaign keeps it: in the party's member cache under the
    // character's own key, which every save of the host carries (see keep_bodies), so that loading a
    // save brings the guest's character back as it was then. Without one (the character is new to this
    // campaign, or the save is older), the build the guest's file brought.
    const char* build_data = body ? body->build : nullptr;
    uint32_t build_size = body ? body->build_size : 0;
    bool from_save = false;
    if (own_build) {
        CachedBuild* kept = find_cached(manager, body->cache_id);
        if (kept && kept->buffer && kept->size && kept->size <= kFaceMax) {
            build_data = kept->buffer;
            build_size = kept->size;
            from_save = true;
        }
    }
    if (own_build && build_data) {
        int key = member;
        CachedBuild* entry = (CachedBuild*)((void* (*)(void*, int*))kCacheSlot)(manager + kManagerCache + 0x10, &key);
        void* arena = field<void*>(manager + kManagerCache, 8);
        char* copy = entry && arena ? (char*)((void* (*)(void*, size_t, size_t))kArenaAllocate)(arena, build_size, 0x10) : nullptr;
        if (copy) {
            companion = *entry;
            memcpy(copy, build_data, build_size);
            entry->size = build_size;
            entry->buffer = copy;
            entry->big_endian = *(uint8_t*)kBuildBigEndian;
            swapped = true;
        }
    }
    uint64_t* cache_root = own_build && !swapped ? &field<uint64_t>(manager, kManagerCacheRoot) : nullptr;
    uint64_t root = cache_root ? *cache_root : 0;
    if (cache_root) *cache_root &= 1;
    uintptr_t result = g_spawner_event(entity, event);
    if (cache_root) *cache_root = root;
    if (swapped && companion.buffer) {
        int key = member;
        CachedBuild* entry = (CachedBuild*)((void* (*)(void*, int*))kCacheSlot)(manager + kManagerCache + 0x10, &key);
        if (entry) *entry = companion;
    }
    if (as_guest) {
        field<int>(slot, kSlotId) = member;
        field<int>(holder, 0x08) = saved[0], field<int>(holder, 0x14) = saved[1], field<int>(holder, 0x18) = saved[2];
    }
    if (body && id == kSpawnerSpawned) {
        if (body->wanted) {
            body->worn = true;
            log_line("party member %d (slot %d) now wears %s's body, %s", member, index, body->character.name,
                     !swapped ? "with a new build" : from_save ? "with the build the host's campaign keeps for it" : "with the build from the guest's file");
        } else {
            log_line("party member %d (slot %d) is itself again", member, index);
            free(body->build);
            memset(body, 0, sizeof *body);
        }
    }
    if ((g_trace || as_guest) && g_spawner_logged++ < 200)
        log_line("party spawner %p event %08x: fixed index %d, slot member %d%s; published member %d class %d race %d gender %d", entity, id,
                 index, member, as_guest ? " (queried for a guest's character)" : "", spawner_output(entity, 0x30),
                 spawner_output(entity, 0x38), spawner_output(entity, 0x40), spawner_output(entity, 0x48));
    return result;
}

// The slot (fixed index) whose member is this one and that wears a guest's body, or -1.
int body_of_member(int member) {
    char* manager = (char*)((void* (*)())kPartyManager)();
    for (int i = 0; manager && member >= 0 && i < kBodies; i++) {
        if (!g_bodies[i].wanted || !g_bodies[i].worn) continue;
        char* slot = (char*)((void* (*)(void*, int))kSlotByIndex)(manager, i);
        if (slot && field<int>(slot, kSlotId) == member) return i;
    }
    return -1;
}

// --- The paperdoll of a guest's character (host) ---
// Each screen's record manager (server) has a paperdoll scene entity at +0x148, which asks its graph
// for the shown member's paperdoll (0x14336EE24: member id and pool slot into its cells, then the
// Spawn event). The scene's spawners are entities of table 0x141E46370 (the ones that report OnSpawned
// back), each with a graph (+0x20) of its own that picks the member's blueprint with a
// BWPartyMemberBlueprintQueryEntity (method table 0x141E0C170, method 5 = events, D27BC17E = query);
// the party spawners' graphs have queries of their own. The DLL keeps the paperdoll spawners from
// their init (method 14) to their deinit (method 18), to know their graphs. A query
// reads four Int32 properties, PartyMemberID (data +0x24, getter 0x144B1C2A5), ClassID (+0x28,
// 0x144B1BF26), GenderID (+0x30, 0x144B1C0FA) and RaceID (+0x2C, 0x144B1C343), and the party
// interface of the entity's realm (+0x18 bit 0) finds the CharacterBlueprintBundle that matches them;
// the paperdoll is that character's PaperdollCharacter. On a slot that wears a guest's character the
// member id is the companion's, so the host's screens showed the companion's body in the guest's armor.
// The paperdoll graphs' queries for that member are asked, for that moment, as the Inquisitor's with
// the guest's choices, as the party spawner is (see spawner_event_hook): the values the getters point
// at are swapped and put back.
const uintptr_t kBlueprintQueryMethods = 0x141E0C170, kBlueprintQueryEvent = 0x1432C4235;
const uint32_t kBlueprintQueryAsk = 0xD27BC17E;
const uintptr_t kQueryInputs[4] = {0x144B1C2A5, 0x144B1BF26, 0x144B1C0FA, 0x144B1C343};  // member, class, gender, race
const uintptr_t kRecordManagerGlobals[4] = {0x142958DB0, 0x142958DA0, 0x142958D98, 0x142958DA8};
const uintptr_t kPaperdollSpawnerMethods = 0x141E46370, kEntityInit = 0x14397997F, kEntityDeinit = 0x143979AAA;
const int kEntityInitSlot = 14, kEntityDeinitSlot = 18;
typedef uintptr_t (*EntityLifeFn)(void* entity, void* a, void* b, void* c);
EntityEventFn2 g_blueprint_query_event = nullptr;
void* g_paperdoll_spawners[32];
int g_paperdoll_spawner_count = 0;
int g_paperdoll_queries_logged = 0;

uintptr_t paperdoll_spawner_init_hook(void* entity, void* a, void* b, void* c) {
    EnterCriticalSection(&g_lock);
    if (g_paperdoll_spawner_count < 32) g_paperdoll_spawners[g_paperdoll_spawner_count++] = entity;
    LeaveCriticalSection(&g_lock);
    return ((EntityLifeFn)kEntityInit)(entity, a, b, c);
}

uintptr_t paperdoll_spawner_deinit_hook(void* entity, void* a, void* b, void* c) {
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_paperdoll_spawner_count; i++)
        if (g_paperdoll_spawners[i] == entity) {
            g_paperdoll_spawners[i] = g_paperdoll_spawners[--g_paperdoll_spawner_count];
            break;
        }
    LeaveCriticalSection(&g_lock);
    return ((EntityLifeFn)kEntityDeinit)(entity, a, b, c);
}

// Whether an entity is in the graph of one of the screens' paperdoll spawners.
bool in_paperdoll_graph(void* entity) {
    void* graph = field<void*>(entity, 0x20);
    bool found = false;
    EnterCriticalSection(&g_lock);
    for (int i = 0; graph && i < g_paperdoll_spawner_count && !found; i++) found = field<void*>(g_paperdoll_spawners[i], 0x20) == graph;
    LeaveCriticalSection(&g_lock);
    return found;
}

int* query_input(void* entity, uintptr_t getter) {
    void* graph = field<void*>(entity, 0x20);
    void* data = field<void*>(entity, 0x28);
    if (!graph || !data) return nullptr;
    alignas(16) uint64_t context[4] = {};
    ((void (*)(void*, void*))kPropertyContext)(graph, context);
    alignas(16) uint64_t property[2] = {};
    void* got = ((void* (*)(void*, void*, void*))getter)(data, property, context);
    return got ? ((int* (*)(void*, void*))kPropertyValue)(got, (void*)kInt32Type) : nullptr;
}

uintptr_t blueprint_query_hook(void* entity, void* event) {
    if (field<uint32_t>(event, 8) != kBlueprintQueryAsk || !(field<uint32_t>(entity, 0x18) & 1) || !in_paperdoll_graph(entity))
        return g_blueprint_query_event(entity, event);
    int* inputs[4];
    for (int i = 0; i < 4; i++) inputs[i] = query_input(entity, kQueryInputs[i]);
    int index = inputs[0] && inputs[1] && inputs[2] && inputs[3] ? body_of_member(*inputs[0]) : -1;
    if (index < 0) return g_blueprint_query_event(entity, event);
    const CustomCharacter& guest = g_bodies[index].character;
    int saved[4] = {*inputs[0], *inputs[1], *inputs[2], *inputs[3]};
    *inputs[0] = (int)kInquisitorMember;
    *inputs[1] = (int)guest.values[0];
    *inputs[2] = (int)guest.values[3];
    *inputs[3] = (int)guest.values[4];
    uintptr_t result = g_blueprint_query_event(entity, event);
    for (int i = 0; i < 4; i++) *inputs[i] = saved[i];
    if (g_paperdoll_queries_logged++ < 20)
        log_line("paperdoll of party member %d (slot %d): %s's body (class %d, gender %d, race %d)", saved[0], index, guest.name,
                 (int)guest.values[0], (int)guest.values[3], (int)guest.values[4]);
    return result;
}

void* replace_method(uintptr_t table, int slot, void* replacement);

// Host: the campaign's server is stopped when the host changes regions or loads a save (the client's
// level loader stops it and makes a new one). Two methods of the object that holds the server (+0x48)
// do it. From then on the host answers guests that it plays no campaign, until the next level's party
// is up (see party_update_hook), so that a guest that follows does not connect to the old server.
const uintptr_t kStopServerEntries[2] = {0x141D5E430, 0x141D5E1D0};
const uintptr_t kStopServers[2] = {0x142ED6F58, 0x142ED6FD9};
typedef void (*StopServerFn)(void* self);
StopServerFn g_stop_servers[2] = {};

template <int N>
void stop_server_hook(void* self) {
    g_server_stopped_at = GetTickCount64();
    g_party_alive_at = 0;
    log_line("the campaign's server stops (a change of level)");
    if (g_trace) {
        log_line("  stopped by method %d (holder %p, server %p); stack:", N, self, field<void*>(self, 0x48));
        log_stack();
    }
    g_stop_servers[N](self);
}

// Diagnostics (ANCHOR_TRACE): the events of the entities that run conversations, on each side.
struct WatchedEntity {
    const char* name;
    uintptr_t table;
    uintptr_t original;
};
WatchedEntity g_conversation_hooks[] = {
    {"server conversation", 0x141DE28B0, 0x1431BE268},
    {"client conversation", 0x141DE0BA0, 0x1431AD64A},
    {"conversation controller", 0x141DE1510, 0x1431AD6AD},
    {"conversation timeline", 0x141DE2630, 0x143E2B845},
};
int g_conversation_logged = 0;

// Conversations. One is started on the server; the server's conversation entity then sends its
// messages (start playing, lines, the choices, stop) to every client, each addressed to that client's
// copy of the entity, and every client plays it: the cinematic, the subtitles, the wheel of choices. In
// single player there is one client. In the campaign a conversation is the Inquisitor's: she speaks the
// player's lines. So in co-op it belongs to the player who has the campaign, the host: a guest's game
// drops the conversation's messages and goes on playing, and the server takes choices and skips only
// from the host.
const uintptr_t kClientConversationEntry = 0x141DE6680;  // listener of the conversation's messages on a client
const uintptr_t kClientConversationHandler = 0x1431CB72B;  // (listener, message)
const uintptr_t kServerConversationEntry = 0x141DE6670;  // listener of the clients' messages on the server
const uintptr_t kServerConversationHandler = 0x1431CB936;
const uint32_t kConversationCategory = 0x116D27A8;
typedef uintptr_t (*MessageHandlerFn)(void* self, void* message);
MessageHandlerFn g_client_conversation = nullptr;
MessageHandlerFn g_server_conversation = nullptr;
int g_conversation_drops = 0;

uintptr_t client_conversation_hook(void* self, void* message) {
    if (!g_host && g_joined) {
        if (g_conversation_drops++ < 40)
            log_line("a conversation message %08x is not played here: the conversation is the host's", field<uint32_t>(message, 0xC));
        return 0;
    }
    return g_client_conversation(self, message);
}

void* connection_player(void* connection);
bool is_guest_player(void* player);

uintptr_t server_conversation_hook(void* self, void* message) {
    void* connection = field<void*>(message, 0x28);
    void* player = connection ? connection_player(connection) : nullptr;
    if (player && is_guest_player(player)) {
        if (g_conversation_drops++ < 40)
            log_line("a guest's conversation message %08x is ignored: the conversation is the host's", field<uint32_t>(message, 0xC));
        return 0;
    }
    return g_server_conversation(self, message);
}

template <int N>
uintptr_t watched_event_hook(void* entity, void* event) {
    if (g_conversation_logged < 600) {
        g_conversation_logged++;
        log_line("%s %p event %08x (thread %lu)", g_conversation_hooks[N].name, entity, field<uint32_t>(event, 8), GetCurrentThreadId());
    }
    return ((uintptr_t (*)(void*, void*))g_conversation_hooks[N].original)(entity, event);
}

void watch_conversations() {
    void* hooks[] = {(void*)watched_event_hook<0>, (void*)watched_event_hook<1>, (void*)watched_event_hook<2>, (void*)watched_event_hook<3>};
    for (int i = 0; i < 4; i++)
        if ((uintptr_t)((void**)g_conversation_hooks[i].table)[5] != g_conversation_hooks[i].original || !replace_method(g_conversation_hooks[i].table, 5, hooks[i]))
            log_line("cannot watch the %s entities", g_conversation_hooks[i].name);
}

// No pause in co-op. A client's menus (and a few other things) ask the server, through its time
// manager's listener, to scale time down to 0 for the whole game. In single player that pauses the
// world; with guests it would stop everyone, so while a guest plays the server leaves the time alone:
// the world goes on for every player, and only the screen of whoever opened the menu stops.
const uintptr_t kTimeListenerEntry = 0x141FADDC0;  // the server time manager's message listener: entry of its table
const uintptr_t kTimeListener = 0x143B5977E;       // (time manager + 0xC0, message)
const uint32_t kTimeScaleRequest = 0xC993FB6D;     // from a client: +0x40 id, +0x44 layer, +0x48 scale
PartyHandlerFn g_time_listener = nullptr;
int g_time_requests_logged = 0;

bool guests_playing() {
    for (int i = 0; i < g_guest_count; i++)
        if (g_guests[i].stage != kReturned && g_guests[i].stage != kGaveUp) return true;
    return false;
}

uintptr_t time_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 0xC) == kTimeScaleRequest) {
        float scale = field<float>(message, 0x48);
        bool ignore = scale < 0.99f && guests_playing();
        if (g_time_requests_logged++ < 50)
            log_line("a client asks for time scale %.2f (id %08x, layer %d)%s", scale, field<uint32_t>(message, 0x40),
                     field<int>(message, 0x44), ignore ? ": ignored, a guest is playing" : "");
        if (ignore) return 0;
    }
    return g_time_listener(self, message);
}

// No leash on guests. The level's party logic keeps the party together: a distance check (a
// DistanceEventEntity) fires when a member gets some 20 to 30 m from the leader, and a teleport entity
// (ServerTeleportEntity) then puts that member next to the leader. For companions the AI drives that is
// how they catch up; in single player the human always is the leader. A guest is no follower: while a
// teleport entity acts on a distance check's event, a character that a guest drives is not moved.
const uintptr_t kDistanceEventMethods = 0x141DAEF20;   // DistanceEventEntity
const uintptr_t kDistanceEvent = 0x1430CDD03;          // entry 5: (entity, event)
const uintptr_t kTeleportEntityMethods = 0x141FB7000;  // ServerTeleportEntity
const uintptr_t kTeleportEntityEvent = 0x143B89BCE;    // entry 5: (entity, event)
const uintptr_t kServerCreatureMethods = 0x141E27CF0;
const int kCreatureTeleportSlot = 100;
const uintptr_t kCreatureTeleport = 0x143315783;  // (creature, transform, flag)
typedef void* (*CreatureTeleportFn)(void* creature, void* transform, bool flag);
CreatureTeleportFn g_creature_teleport = nullptr;
EntityEventFn2 g_distance_event = nullptr;
EntityEventFn2 g_teleport_entity_event = nullptr;
DWORD g_distance_thread = 0;  // the thread inside a distance check's event, and how deep
int g_distance_depth = 0;
int g_leash_depth = 0;        // inside a teleport entity's event that a distance check caused
int g_teleports_logged = 0;

uintptr_t distance_event_hook(void* entity, void* event) {
    DWORD thread = GetCurrentThreadId();
    bool server = g_guest_count > 0 && (g_distance_depth == 0 || g_distance_thread == thread);
    if (!server) return g_distance_event(entity, event);
    g_distance_thread = thread;
    g_distance_depth++;
    uintptr_t result = g_distance_event(entity, event);
    g_distance_depth--;
    return result;
}

uintptr_t teleport_entity_event_hook(void* entity, void* event) {
    bool leash = g_distance_depth > 0 && g_distance_thread == GetCurrentThreadId();
    if (leash) g_leash_depth++;
    uintptr_t result = g_teleport_entity_event(entity, event);
    if (leash) g_leash_depth--;
    return result;
}

// Host: a guest's own character is made where the level's spawner for its slot stands, which can be
// far from the party, and once it was seen falling through the ground (made before the ground there
// was solid). A second after the guest gets it, it is put next to the host's character; and a guest's
// character that ends up far below the host's (falling) is put back there.
const int kServerPosition = 0x680;  // server creature: x, y, z
const float kFallen = 150.0f;       // metres below the host's character

void put_beside(void* creature, const float* at, float side) {
    alignas(16) float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, at[0] + side, at[1] + 0.3f, at[2], 1};
    CreatureTeleportFn teleport = g_creature_teleport ? g_creature_teleport : (CreatureTeleportFn)kCreatureTeleport;
    teleport(creature, transform, true);
}

void place_guests() {
    void* players = server_globals() ? field<void*>(server_globals(), 0x60) : nullptr;
    void* host = players ? ((void* (*)(void*))kFirstHuman)(players) : nullptr;
    void* leader = host ? field<void*>(host, kPlayerCharacter) : nullptr;
    if (!leader) return;
    float there[3];
    memcpy(there, &field<float>(leader, kServerPosition), sizeof there);
    if (!(there[1] > -1e6f && there[1] < 1e6f)) return;
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_guest_count; i++) {
        Guest& guest = g_guests[i];
        if (guest.stage != kDone) continue;
        void* character = slot_character(guest.slot);
        if (!character || character == leader || field<void*>(character, kCharacterPlayer) != guest.player) continue;
        float y = field<float>(character, kServerPosition + 4);
        bool fallen = !(y > there[1] - kFallen);
        bool fresh = guest.body >= 0 && !guest.placed && now > guest.playing_since + 1000;
        if (!fallen && !fresh) continue;
        guest.placed = true;
        put_beside(character, there, 1.5f + 1.0f * i);
        log_line("guest player %p's character was %s: put next to the host's", guest.player,
                 fallen ? "falling, far below the host's character" : "made away from the party");
    }
}

void* creature_teleport_hook(void* creature, void* transform, bool flag) {
    void* driver = field<void*>(creature, kCharacterPlayer);
    bool human = driver && !field<uint8_t>(driver, kPlayerIsAi);
    bool leash = g_leash_depth > 0 && g_distance_thread == GetCurrentThreadId();
    if (human && leash && is_guest_player(driver)) {
        if (g_teleports_logged++ < 5) log_line("a guest's character strayed from the leader: left where it is");
        return nullptr;
    }
    if (g_trace && human && g_teleports_logged++ < 12) {
        const float* to = (const float*)transform + 12;
        log_line("a human's character %p is teleported to (%.1f, %.1f, %.1f), flag %d; stack:", creature, to[0], to[1], to[2], (int)flag);
        log_stack();
    }
    return g_creature_teleport(creature, transform, flag);
}

// The exact call chain from a context, as far as the unwind data goes (functions the protection
// rewrote have none). In a frame that returns to the message dispatcher (0x14304B8FC), r14 is the message.
void log_unwound(const CONTEXT* c) {
    CONTEXT frame = *c;
    char line[1000];
    int used = 0;
    for (int depth = 0; depth < 24; depth++) {
        DWORD64 image = 0;
        PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(frame.Rip, &image, nullptr);
        used += snprintf(line + used, sizeof line - used, "%llx%s ", (unsigned long long)frame.Rip, entry ? "" : "?");
        if (!entry) break;
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, frame.Rip, entry, &frame, &handler_data, &establisher, nullptr);
        if (!frame.Rip || frame.Rip < kImageBase || frame.Rip >= kImageBase + kImageSize) break;
        uint32_t ids[2] = {};
        SIZE_T got = 0;
        if (frame.Rip == 0x14304B8FC && ReadProcessMemory(GetCurrentProcess(), (char*)frame.R14 + 8, ids, sizeof ids, &got) && got == sizeof ids)
            used += snprintf(line + used, sizeof line - used, "[message %08x/%08x] ", ids[0], ids[1]);
    }
    log_line("  unwound: %s", line);
}

// Logs where the game faults, so that a crash leaves a trace: the faulting instruction, the address
// it touched, and the values on the stack that can be return addresses into the game.
int g_faults_logged = 0;

LONG CALLBACK fault_logger(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || g_faults_logged >= 3) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t at = (uintptr_t)record->ExceptionAddress;
    if (at < kImageBase || at >= kImageBase + kImageSize) return EXCEPTION_CONTINUE_SEARCH;
    g_faults_logged++;
    const CONTEXT* c = info->ContextRecord;
    log_line("access violation at %p (%s %p); rcx %p rdx %p rbx %p rsi %p rdi %p", record->ExceptionAddress,
             record->ExceptionInformation[0] ? "writing" : "reading", (void*)record->ExceptionInformation[1], (void*)c->Rcx,
             (void*)c->Rdx, (void*)c->Rbx, (void*)c->Rsi, (void*)c->Rdi);
    const uintptr_t* slot = (const uintptr_t*)c->Rsp;
    const uintptr_t* top = (const uintptr_t*)((NT_TIB*)NtCurrentTeb())->StackBase;
    char line[1000];
    int used = 0, found = 0;
    for (; slot < top && found < 40; slot++) {
        if (*slot < kCodeStart + 8 || *slot >= kCodeEnd || !follows_call(*slot)) continue;
        used += snprintf(line + used, sizeof line - used, "%llx ", (unsigned long long)*slot);
        if (++found % 8 == 0) {
            log_line("    %s", line);
            used = 0;
        }
    }
    if (used) log_line("    %s", line);
    log_unwound(c);
    const struct {
        const char* name;
        DWORD64 value;
    } registers[] = {{"rcx", c->Rcx}, {"rdx", c->Rdx}, {"rbx", c->Rbx}, {"rsi", c->Rsi}, {"rdi", c->Rdi}, {"rbp", c->Rbp}};
    used = 0;
    for (const auto& r : registers) {
        uintptr_t table = 0;
        SIZE_T got = 0;
        if (r.value > 0x10000 && ReadProcessMemory(GetCurrentProcess(), (void*)r.value, &table, sizeof table, &got) && got == sizeof table &&
            table >= kImageBase && table < kImageBase + kImageSize)
            used += snprintf(line + used, sizeof line - used, "%s->%llx ", r.name, (unsigned long long)table);
    }
    if (used) log_line("  tables: %s", line);
    return EXCEPTION_CONTINUE_SEARCH;
}

// Diagnostics (ANCHOR_TRACE): the UI system is told of each change of UI state (2/3 loading single
// or multiplayer, 5 playing, 7 title screen and menus) through this method; log the new state and who changed it.
const uintptr_t kUiStateListenerMethods = 0x141EA8170;
const uintptr_t kUiStateChanged = 0x143461C6C;  // entry 5: (UI system + 0x30, ?, state record with the state at +8)
typedef uintptr_t (*UiStateChangedFn)(void* self, void* a2, void* state, void* a4);
UiStateChangedFn g_ui_state_changed = nullptr;

// Join from the main menu (ANCHOR=join:<address>): the guest starts like single player. The player
// presses a key on the title screen, as for single player: that signs the user in, which binds the
// keyboard or controller and loads the profile, and the UI enters the frontend. Without it the game
// shows no HUD and ignores every key. A few seconds after the frontend is entered the client is told
// to connect, with the message a client started with -Client.ServerIp posts.
const uint32_t kUiCategory = 0x005973B9;
const uint32_t kUiEnterFrontend = 0x4C885C74;  // UIEnterFrontendMessage
const float kJoinDelay = 3.0f;                 // seconds after entering the frontend
const uintptr_t kClientGlobals = 0x1429C2A50;  // pointer: +8 the client's message dispatcher
const uintptr_t kAllocate = 0x142FDDD27;       // void*(size, arena)
const uintptr_t kMessageArena = 0x1426C6350;
const uintptr_t kConnectMessage = 0x1431194CC;  // makes the client's "connect to server" message (0x90 bytes); +0x28 address
const uintptr_t kStringAssign = 0x143013F60;    // void(string, const char*, length)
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

void post_connect(const char* address, float delay) {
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

// Guest, in the main menu: asks the host which campaign it plays, from a socket of its own, before
// connecting. With a character of its own in that campaign the guest connects at once; without one it
// makes one first (see keep_new_character). Called on the UI's thread; it waits a moment for the
// answer, and comes back a second later when there is none.
enum HelloState { kNoHello, kAskingHost, kHostAnswered };
HelloState g_hello = kNoHello;
ULONGLONG g_hello_next = 0;
int g_hello_tries = 0;
bool g_need_character = false;  // guest: the host's campaign has no character of this guest's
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
    sendto(udp, hello, sizeof hello, 0, (const sockaddr*)&host, sizeof host);
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(udp, &readable);
    timeval wait = {0, 300000};
    char reply[256];
    int got = select(0, &readable, nullptr, nullptr, &wait) == 1 ? recv(udp, reply, sizeof reply, 0) : -1;
    closesocket(udp);
    Welcome welcome;
    if (got < 9 + (int)sizeof welcome || memcmp(reply, kSideMagic, 8) != 0 || reply[8] != kWelcome) {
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

uintptr_t ui_state_changed_hook(void* self, void* a2, void* state, void* a4) {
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

// Diagnostics (ANCHOR_TRACE): every message the client's party manager handles.
const uintptr_t kClientPartyMethods = 0x141E63BB0;  // method table at client party manager + 0x178
const uintptr_t kClientPartyHandler = 0x143424467;  // entry 0: (client party manager + 0x178, message)
typedef uintptr_t (*ClientPartyHandlerFn)(void* self, void* message);
ClientPartyHandlerFn g_client_party_handler = nullptr;
int g_client_party_logged = 0;

uintptr_t client_party_handler_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    // Ticking messages would flood the log: only the party manager's own category, and a bounded number.
    if (category == 0x99B68D58 && g_client_party_logged++ < 200)
        log_line("client party message type %08x: +0x40 %08x +0x44 %08x +0x48 %08x +0x50 %016llx", type,
                 field<uint32_t>(message, 0x40), field<uint32_t>(message, 0x44), field<uint32_t>(message, 0x48),
                 (unsigned long long)field<uint64_t>(message, 0x50));
    return g_client_party_handler(self, message);
}

// Every message the UI system gets passes here. It starts the join from the menu (see above) and, for
// diagnostics (ANCHOR_TRACE), logs the first messages of each kind, so that the host's and the
// guest's sequences can be compared.
const uintptr_t kUiSystemMethods = 0x141EA8138;  // method table at UI system + 0x20 (the game's own UI class)
const uintptr_t kUiSystemHandler = 0x143558D23;  // entry 0: (UI system + 0x20, message); ends in the base's 0x143460B97
ClientPartyHandlerFn g_ui_handler = nullptr;
struct SeenMessage {
    uint32_t category, type;
    int count;
};
SeenMessage g_ui_seen[1024];
int g_ui_seen_count = 0;
const int kUiMessagesLogged = 8;  // of each kind, so that the ones that tick do not flood the log

// The client's character-creation holder (client party manager + 0x350) asks for the player's character
// when a level is loaded; in single player the server's character-creation manager answers at once,
// from the save. The host keeps that answer to send to guests. A guest's game has no server of its
// own, so nobody answers there, and the DLL does it with the host's character.
const uintptr_t kCreatorHolderMethods = 0x141E84080;  // method table of the holder's listener (holder + 0x68)
const uintptr_t kCreatorHolderHandler = 0x1434D0B22;  // entry 0: (listener, message)
const uint32_t kCreatorCategory = 0xA3E89A35;
const uint32_t kAskCharacterData = 0xBECA5D35;      // CharacterCreationRequestPlayerCharacterDataMessage
const uint32_t kCharacterData = 0xA5451D27;         // CharacterCreationResponsePlayerCharacterDataMessage
const uintptr_t kCharacterDataMessage = 0x144B2BA43;  // makes one (0x68 bytes)
const uintptr_t kCreatorDispatcher = 0x142907268;     // pointer to the dispatcher these messages go through
const uintptr_t kMessageDestroy = 0x1438BBD35;        // void(message): a message that was not sent over the network
ClientPartyHandlerFn g_creator_holder = nullptr;

// Guest: rebuilds the host's face record (see flatten_face) in the holder's empty vector, with the
// game's own allocator, so that the game frees it as one of its own. Call with g_lock held.
// Rebuilds a flattened face (see flatten_record) as a record, with the game's own allocator so that the
// game frees it as one of its own, into `record` (0xE8 bytes). head_id >= 0 replaces the record's head
// override id (index byte 0), the id a character's appearance component looks the record up by.
bool build_record(const Blob& face, int head_id, char* record) {
    if (!face.ready || !face.size) return false;
    const char* in = face.data;
    const char* limit = face.data + face.size;
    auto take = [&](uint32_t length) -> const char* {
        if (length > (uint32_t)(limit - in)) return nullptr;
        const char* at = in;
        in += length;
        return at;
    };
    const char* version = take(4);
    const char* index = take(8);
    uint32_t sizes[6], head_count = 0;
    for (uint32_t& size : sizes) {
        const char* at = take(4);
        if (!at) return false;
        memcpy(&size, at, 4);
    }
    const char* count = take(4);
    if (!version || !index || !count) return false;
    memcpy(&head_count, count, 4);
    if (head_count > 16) return false;
    uint32_t head_sizes[16];
    for (uint32_t i = 0; i < head_count; i++) {
        const char* at = take(4);
        if (!at) return false;
        memcpy(&head_sizes[i], at, 4);
    }
    void* arena = (void*)kMessageArena;
    auto allocate = [&](uint32_t length) -> char* {
        char* memory = length ? (char*)((void* (*)(size_t, void*))kAllocate)(length, arena) : nullptr;
        return memory;
    };
    auto fill = [&](GameVector& vector, const char* data, uint32_t length) -> bool {
        vector = {nullptr, nullptr, nullptr, arena};
        if (!length) return true;
        char* memory = allocate(length);
        if (!memory) return false;
        memcpy(memory, data, length);
        vector = {memory, memory + length, memory + length, arena};
        return true;
    };
    memset(record, 0, kFaceRecord);
    memcpy(record + kFaceIndexBytes, index, 8);
    if (head_id >= 0) record[kFaceIndexBytes] = (char)head_id;
    for (int i = 0; i < 6; i++) {
        const char* data = take(sizes[i]);
        if (!data || !fill(*(GameVector*)(record + kFaceArrays[i]), data, sizes[i])) return false;
    }
    GameVector& heads = *(GameVector*)(record + kFaceHeads);
    char* list = allocate(head_count * sizeof(GameVector));
    if (head_count && !list) return false;
    heads = {list, list + head_count * sizeof(GameVector), list + head_count * sizeof(GameVector), arena};
    for (uint32_t i = 0; i < head_count; i++) {
        const char* data = take(head_sizes[i]);
        if (!data || !fill(((GameVector*)list)[i], data, head_sizes[i])) return false;
    }
    return true;
}

// Puts a face record in a client's character-creation holder: in place of the one with the same head
// id, or added to the vector (a new array; the old one is left to the game's heap, as it may still be
// read this frame). Call with g_lock held.
bool put_face_record(char* holder, const Blob& face, int head_id) {
    GameVector* records = (GameVector*)(holder + 0x48);
    void* arena = (void*)kMessageArena;
    alignas(16) char record[kFaceRecord];
    if (!build_record(face, head_id, record)) return false;
    size_t count = (size_t)(records->end - records->begin) / kFaceRecord;
    for (size_t i = 0; i < count; i++) {
        char* existing = records->begin + i * kFaceRecord;
        if (existing[kFaceIndexBytes] == record[kFaceIndexBytes]) {
            memcpy(existing, record, kFaceRecord);  // the old one's arrays are left behind
            return true;
        }
    }
    char* array = (char*)((void* (*)(size_t, void*))kAllocate)((count + 1) * kFaceRecord, arena);
    if (!array) return false;
    if (count) memcpy(array, records->begin, count * kFaceRecord);
    memcpy(array + count * kFaceRecord, record, kFaceRecord);
    *records = {array, array + (count + 1) * kFaceRecord, array + (count + 1) * kFaceRecord, arena};
    return true;
}

// Guest: the host's face record, in the holder's empty vector.
void install_face(char* holder) {
    GameVector* records = (GameVector*)(holder + 0x48);
    if (!g_face.ready || !g_face.size || records->begin != records->end) return;
    if (!put_face_record(holder, g_face, -1)) return;
    const char* index = records->begin + kFaceIndexBytes;
    log_line("the host's character's face is in place: head %d, gender %d, race %d, hair %d", (int8_t)index[0],
             (int8_t)index[1], (int8_t)index[2], (int8_t)index[3]);
}

int g_creator_logged = 0;

// A player's own character, made in its own game: in a new game the character creator's first screens
// (race, class, difficulty) come before the prologue loads, and the level's question for the player's
// character is then answered without a name. The head screen in the prologue makes the face record
// and, when the player accepts, gives the character its name. The DLL keeps the character then, as the
// player's character for co-op (see load_my_character).
ULONGLONG g_named_at = 0;      // when it was first seen with a name and a face

// The character made, waiting for its build (see capture_my_build).
CustomCharacter g_new_character;
Blob g_new_face;
bool g_have_new = false;
ULONGLONG g_build_deadline = 0;
const ULONGLONG kBuildWait = 20000;  // without a build by then, the character is kept without one
const ULONGLONG kProbeWait = 150000; // ANCHOR_BUILD_PROBE: the prologue goes on that long first

ULONGLONG g_face_probe_next = 0;

uint32_t blob_hash(const Blob& blob) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < blob.size; i++) hash = (hash ^ (uint8_t)blob.data[i]) * 16777619u;
    return hash;
}

// Called often on the game's main thread.
void keep_new_character() {
    if (g_host || g_joined || !g_holder) return;
    ULONGLONG now = GetTickCount64();
    if (g_creating && !g_have_new) {
        const char* name = field<const char*>(g_holder, kHolderName);
        const GameVector* records = (const GameVector*)(g_holder + 0x48);
        if (!name || !name[0] || records->end - records->begin < kFaceRecord) {
            g_named_at = 0;
            return;
        }
        // The name is given just before the face is baked, in one call; a second later both are done.
        if (!g_named_at) g_named_at = now;
        if (now < g_named_at + 1000) return;
        CustomCharacter character = {};
        memcpy(character.values, g_holder + kHolderValues, sizeof character.values);
        memcpy(character.more, g_holder + kHolderMore, sizeof character.more);
        strncpy(character.name, name, sizeof character.name - 1);
        Blob face = {};
        if (!flatten_record(records->begin, face)) {
            g_creating = false;
            log_line("the new character %s has a face too large to keep", character.name);
            return;
        }
        char id[33];
        character_id(character, id);
        if (!g_have_campaign) {
            g_creating = false;
            log_line("a new character %s (%s) was made, but no host told this game its campaign: not kept", character.name, id);
            free(face.data);
            return;
        }
        if (!g_build_probe) g_creating = false;
        free(g_new_face.data);
        g_new_character = character;
        g_new_face = face;
        g_have_new = true;
        g_build_deadline = now + (g_build_probe ? kProbeWait : kBuildWait);
        EnterCriticalSection(&g_lock);
        g_build_stage = kBuildWanted;
        LeaveCriticalSection(&g_lock);
        log_line("your new character %s has a name and a face: now its build", character.name);
        return;
    }
    if (!g_have_new) return;
    if (g_build_probe && now >= g_face_probe_next) {
        // Diagnostics: whether the face record still changes after the name was given.
        g_face_probe_next = now + 5000;
        const GameVector* records = (const GameVector*)(g_holder + 0x48);
        Blob later = {};
        if (records->end - records->begin >= kFaceRecord && flatten_record(records->begin, later))
            log_line("probe: the face record is %u bytes, hash %08x (at the name: %u bytes, hash %08x)", later.size,
                     blob_hash(later), g_new_face.size, blob_hash(g_new_face));
        free(later.data);
    }
    EnterCriticalSection(&g_lock);
    bool taken = g_build_stage == kBuildTaken;
    LeaveCriticalSection(&g_lock);
    if (g_build_probe ? now < g_build_deadline : !taken && now < g_build_deadline) return;
    g_creating = false;
    g_have_new = false;
    EnterCriticalSection(&g_lock);
    Blob build = g_new_build;
    g_new_build = {};
    g_build_stage = kBuildIdle;
    LeaveCriticalSection(&g_lock);
    if (!build.data) log_line("your new character got no build in time: it starts from its blueprint");
    build.ready = true;
    CustomCharacter character = g_new_character;
    Blob face = g_new_face;
    g_new_face = {};
    {
        // The face as it is now, in case the game was still working on it when the name was given.
        const GameVector* records = (const GameVector*)(g_holder + 0x48);
        Blob now_face = {};
        if (records->end - records->begin >= kFaceRecord && flatten_record(records->begin, now_face)) {
            bool same = now_face.size == face.size && memcmp(now_face.data, face.data, face.size) == 0;
            log_line("the new character's face %s since the name was given (%u bytes, hash %08x)", same ? "is unchanged" : "CHANGED",
                     now_face.size, blob_hash(now_face));
            free(face.data);
            face = now_face;
        }
    }
    char id[33];
    character_id(character, id);
    wchar_t path[MAX_PATH];
    bool kept = my_character_path(path) && write_character(path, character, face, build);
    log_line("%s your new character %s (%s; class %d, subclass %d, gender %d, race %d), face of %u bytes, build of %u bytes",
             kept ? "kept" : "could NOT keep", character.name, id, character.values[0], character.values[1], character.values[3],
             character.values[4], face.size, build.size);
    EnterCriticalSection(&g_lock);
    g_mine = character;
    free(g_my_face.data);
    g_my_face = face;
    free(g_my_build.data);
    g_my_build = build;
    g_have_mine = true;
    g_mine_taken = false;
    LeaveCriticalSection(&g_lock);
    if (g_join_address[0]) {
        // The game cannot go from its own level to a server elsewhere (it crashes on the way): back to
        // the main menu first, and from there to the host (see ui_state_changed_hook).
        log_line("going back to the main menu, to connect to %s from there", g_join_address);
        g_connect_at_menu = true;
        post_exit_to_menu();
    }
}

uintptr_t creator_holder_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    g_holder = (char*)self - 0x68;
    if (!g_host && !g_joined && category == kCreatorCategory && type == kCharacterData) {
        const char* name = field<const char*>(message, 0x40);
        bool unnamed = !name || !name[0];
        // The title screen's level is answered with nothing (class -1), a loaded save with a name.
        bool creating = unnamed && field<int32_t>(message, 0x28) != -1;
        if (creating && !g_creating) log_line("a new character is being made: it will be kept once it has a name and a face");
        g_creating = creating;
        g_named_at = 0;
    }
    if (g_trace && category == kCreatorCategory && g_creator_logged++ < 400) {
        char* holder = (char*)self - 0x68;
        const GameVector* records = (const GameVector*)(holder + 0x48);
        log_line("creator message %08x: +0x28 %d %d %d %d %d %d +0x48 %08x; holder %p values %d %d %d %d %d %d, %d face records",
                 type, field<int32_t>(message, 0x28), field<int32_t>(message, 0x2C), field<int32_t>(message, 0x30),
                 field<int32_t>(message, 0x34), field<int32_t>(message, 0x38), field<int32_t>(message, 0x3C),
                 field<uint32_t>(message, 0x48), holder, field<int32_t>(holder, 8), field<int32_t>(holder, 0xC),
                 field<int32_t>(holder, 0x10), field<int32_t>(holder, 0x14), field<int32_t>(holder, 0x18),
                 field<int32_t>(holder, 0x1C), (int)((records->end - records->begin) / kFaceRecord));
    }
    // The title screen's level gets an empty answer (no save loaded): only a named character is kept.
    if (g_host && category == kCreatorCategory && type == kCharacterData && field<const char*>(message, 0x40) &&
        field<const char*>(message, 0x40)[0]) {
        CustomCharacter character = {};
        memcpy(character.values, (char*)message + 0x28, sizeof character.values);
        memcpy(character.more, (char*)message + 0x48, sizeof character.more);
        const char* name = field<const char*>(message, 0x40);
        if (name) strncpy(character.name, name, sizeof character.name - 1);
        EnterCriticalSection(&g_lock);
        g_character = character;
        g_have_character = true;
        LeaveCriticalSection(&g_lock);
        log_line("the save's character: %s (%d %d %d %d %d %d)", character.name, character.values[0], character.values[1],
                 character.values[2], character.values[3], character.values[4], character.values[5]);
    }
    uintptr_t result = g_creator_holder(self, message);
    if (!g_host && g_joined && category == kCreatorCategory && type == kAskCharacterData) {
        EnterCriticalSection(&g_lock);
        CustomCharacter character = g_character;
        bool have = g_have_character;
        LeaveCriticalSection(&g_lock);
        if (have) {
            // The face record first: the game looks it up when the character spawns, or on the
            // "ready" that follows this question.
            EnterCriticalSection(&g_lock);
            install_face((char*)self - 0x68);
            LeaveCriticalSection(&g_lock);
            alignas(16) uint8_t answer[0x100] = {};
            ((void (*)(void*))kCharacterDataMessage)(answer);
            memcpy(answer + 0x28, character.values, sizeof character.values);
            memcpy(answer + 0x48, character.more, sizeof character.more);
            ((void (*)(void*, const char*, unsigned))kStringAssign)(answer + 0x40, character.name,
                                                                   (unsigned)strlen(character.name));
            ((void (*)(void*, void*))kPostMessage)(*(void**)kCreatorDispatcher, answer);
            ((void (*)(void*))kStringRelease)(answer + 0x40);  // as the game's own answer does
            ((void (*)(void*))kMessageDestroy)(answer);
            log_line("the game asked for the player's character: given the host's, %s", character.name);
        } else {
            log_line("the game asked for the player's character before the host sent it");
        }
    }
    return result;
}

// The level's UI graph entities (ClientUIGraphEntity) run the UI graphs: the HUD, the PC overlay (Esc and
// the menu keys), the tooltips. The level's logic starts each one with an event named after one of the
// graph's entry nodes, and the HUD graph's nodes are also what enable the game input. A guest never gets
// those events (they come with the save-load flow), so the DLL keeps track of the entities and, once
// the guest plays, sends them the events that start them.
const uintptr_t kUiGraphMethods = 0x141F764B0;
const int kUiGraphEventSlot = 5;
const uintptr_t kUiGraphEvent = 0x143A16A63;  // (entity, event): event +8 = id, djb2-xor hash of an entry node's name
const int kUiGraphInitSlot = 14;
const uintptr_t kUiGraphInit = 0x14397997F;
const int kUiGraphDeinitSlot = 18;
const uintptr_t kUiGraphDeinit = 0x143979AAA;
const int kUiGraphRunning = 0x40;  // byte; entity +0x28 data, data +0x28 graph asset, asset +0x10 name
typedef uintptr_t (*EntityFn)(void* entity);
typedef uintptr_t (*EntityEventFn)(void* entity, void* event);
EntityFn g_ui_graph_init = nullptr;
EntityFn g_ui_graph_deinit = nullptr;
EntityEventFn g_ui_graph_event = nullptr;
void* g_ui_graphs[256];
int g_ui_graph_count = 0;
int g_ui_graph_events_logged = 0;

const char* ui_graph_name(void* entity) {
    char* data = field<char*>(entity, 0x28);
    char* graph = data ? field<char*>(data, 0x28) : nullptr;
    const char* name = graph ? field<const char*>(graph, 0x10) : nullptr;
    return name ? name : "";
}

uint32_t event_id(const char* name) {
    uint32_t id = 0x1505;
    for (; *name; name++) id = id * 33 ^ (uint8_t)*name;
    return id;
}

uintptr_t ui_graph_init_hook(void* entity) {
    EnterCriticalSection(&g_lock);
    if (g_ui_graph_count < (int)(sizeof g_ui_graphs / sizeof *g_ui_graphs)) g_ui_graphs[g_ui_graph_count++] = entity;
    LeaveCriticalSection(&g_lock);
    return g_ui_graph_init(entity);
}

uintptr_t ui_graph_deinit_hook(void* entity) {
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_ui_graph_count; i++)
        if (g_ui_graphs[i] == entity) {
            g_ui_graphs[i] = g_ui_graphs[--g_ui_graph_count];
            break;
        }
    LeaveCriticalSection(&g_lock);
    return g_ui_graph_deinit(entity);
}

// Whether this game's HUD shows: the HUD graph stops while a full screen (Character Record, Inventory,
// map, menus) is open and starts again when it closes.
const char kHudGraph[] = "UI/Flow/Graph/HUD/HUD_CombinedHUD_Graph";
volatile bool g_hud_visible = true;
volatile bool g_hud_seen = false;  // the HUD's graph was seen running at least once

// Guest: with ANCHOR_GUEST_SCREENS=0 the Character Record and Inventory are not opened (the hero
// screens graph opens them on these events). They are on by default (see answer_my_screen). They were
// off for a while because the host's first screen of a session then often waited forever; the cause
// was event syncs fired twice (see event_sync_listener_hook).
const char kHeroScreensGraph[] = "UI/Flow/Graph/GLO/GLO_HeroScreens_Graph";
const uint32_t kOpenInventory = 0x7546E7CF, kOpenCharacterRecord = 0xA6E30A81;
bool g_guest_screens_off = false;  // ANCHOR_GUEST_SCREENS=0 turns the guest's own screens off
bool g_screen_answer_off = false;  // diagnostics, ANCHOR_SCREEN_ANSWER=0: the guest's screens get no answer
// Experiment (ANCHOR_PAPERDOLL_NATIVE=1): the DLL leaves the paperdoll screens to the game on both sides
// (no dropped guest requests, no answer routing, no local answers), to see what a server that is not
// made single player (ANCHOR_SPAWN_FLAGS=24=0) does with several players' screens.
bool g_paperdoll_native = false;
bool g_screens_refused_logged = false;
ULONGLONG g_screen_refused_at = 0;
const char kHudOverlayGraph[] = "UI/Flow/Graph/HUD/HUD_PC_Overlay";
const uint32_t kOverlayHide = 0x7C85F065;  // "Hide", which comes right after the screen's event

uintptr_t ui_graph_event_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    if (!g_host && g_guest_screens_off && (id == kOpenInventory || id == kOpenCharacterRecord) &&
        strcmp(ui_graph_name(entity), kHeroScreensGraph) == 0) {
        if (!g_screens_refused_logged) log_line("the Character Record and Inventory are not open to guests yet: the key does nothing");
        g_screens_refused_logged = true;
        g_screen_refused_at = GetTickCount64();
        // The HUD was stopped for the screen just before: it is started again.
        void* hud = nullptr;
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < g_ui_graph_count && !hud; i++)
            if (strcmp(ui_graph_name(g_ui_graphs[i]), kHudGraph) == 0) hud = g_ui_graphs[i];
        LeaveCriticalSection(&g_lock);
        if (hud && !field<uint8_t>(hud, kUiGraphRunning)) {
            alignas(16) uint8_t start[0x40] = {};
            field<uint32_t>(start, 8) = event_id("EnterScreen");
            g_ui_graph_event(hud, start);
            g_hud_visible = field<uint8_t>(hud, kUiGraphRunning) != 0;
            if (g_hud_visible) g_hud_seen = true;
        }
        return 0;
    }
    if (!g_host && id == kOverlayHide && GetTickCount64() < g_screen_refused_at + 300 && strcmp(ui_graph_name(entity), kHudOverlayGraph) == 0)
        return 0;
    int before = field<uint8_t>(entity, kUiGraphRunning);
    uintptr_t result = g_ui_graph_event(entity, event);
    int after = field<uint8_t>(entity, kUiGraphRunning);
    if (before != after && strcmp(ui_graph_name(entity), kHudGraph) == 0) {
        g_hud_visible = after != 0;
        if (after) g_hud_seen = true;
    }
    if (g_trace && g_ui_graph_events_logged < 300) {
        g_ui_graph_events_logged++;
        log_line("UI graph %s (%p) got event %08x: running %d -> %d (thread %lu)", ui_graph_name(entity), entity,
                 field<uint32_t>(event, 8), before, after, GetCurrentThreadId());
    }
    return result;
}

// The events the host's own graphs get when its save loads, in that order.
const uint32_t kUiGraphStart = 0xDE11E65D;  // starts a graph that has no named entry node
struct UiStart {
    const char* graph;
    const char* event;  // entry node; null: kUiGraphStart
};
const UiStart kGuestUiStarts[] = {
    {"UI/Sound/GlobalUISoundMapper", nullptr},
    {"UI/Flow/Graph/HUD/HUD_CombinedHUD_Graph", "EnterScreen"},
    {"UI/Flow/Graph/GLO/GLO_ToolTipManager", "Setup"},
    {"UI/Flow/Graph/HUD/HUD_PC_Overlay", "Show"},
};
// Called on the UI's own thread (from its message handler).
void start_guest_ui() {
    if (!g_ui_start_at || GetTickCount64() < g_ui_start_at || !g_ui_graph_event) return;
    g_ui_start_at = 0;
    g_portraits_refresh_at = GetTickCount64() + 2000;
    g_portraits_refreshes = 4;
    for (const UiStart& start : kGuestUiStarts) {
        void* entity = nullptr;
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < g_ui_graph_count && !entity; i++)
            if (strcmp(ui_graph_name(g_ui_graphs[i]), start.graph) == 0) entity = g_ui_graphs[i];
        LeaveCriticalSection(&g_lock);
        if (!entity) {
            log_line("UI graph %s not found", start.graph);
        } else if (field<uint8_t>(entity, kUiGraphRunning)) {
            log_line("UI graph %s already runs", start.graph);
        } else {
            alignas(16) uint8_t event[0x40] = {};
            field<uint32_t>(event, 8) = start.event ? event_id(start.event) : kUiGraphStart;
            g_ui_graph_event(entity, event);
            log_line("UI graph %s was sent '%s': %s", start.graph, start.event ? start.event : "start",
                     field<uint8_t>(entity, kUiGraphRunning) ? "it runs" : "it still does not run");
            if (strcmp(start.graph, kHudGraph) == 0) {
                g_hud_visible = field<uint8_t>(entity, kUiGraphRunning) != 0;
                if (g_hud_visible) g_hud_seen = true;
            }
        }
    }
}

// The main menu's UI graph starts a new game, and with it the character creator, on its entry node
// "Start new Game", which its New Game choice reaches. A guest without a character of its own in the
// host's campaign is sent there at once.
const char kStartMenuGraph[] = "UI/Flow/Graph/PRE/PRE_StartMenu_Graph";

void open_creator() {
    if (!g_open_creator || !g_ui_graph_event) return;
    g_open_creator = false;
    void* entity = nullptr;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_ui_graph_count && !entity; i++)
        if (strcmp(ui_graph_name(g_ui_graphs[i]), kStartMenuGraph) == 0) entity = g_ui_graphs[i];
    LeaveCriticalSection(&g_lock);
    if (!entity || !field<uint8_t>(entity, kUiGraphRunning)) {
        log_line("the main menu is not there: choose New Game to make your character");
        return;
    }
    // As the menu's own New Game does: the menu goes away, then the new game starts.
    static const char* const kNodes[] = {"HideStartMenu", "Start new Game"};
    for (const char* node : kNodes) {
        alignas(16) uint8_t event[0x40] = {};
        field<uint32_t>(event, 8) = event_id(node);
        g_ui_graph_event(entity, event);
    }
    log_line("the character creator was opened");
}

// No pause in co-op, on the client either. A menu pauses the game through the UI system: unless its
// "paused" flag (+0x9838) is set already, it stops the client's own clock and asks the server to stop
// the world (which the server refuses while guests play, see time_listener_hook). A client whose clock
// stopped while the server's went on shows the other players' characters where they were, for good.
// So while a co-op game is on, the flag is kept set: the UI then takes the game for paused already
// and stops nothing.
const int kUiPaused = 0x9838;
bool g_pause_held = false;

void hold_pause_off(char* ui) {
    if (!ui) return;
    bool coop = g_host ? guests_playing() : g_joined;
    if (coop) {
        if (!g_pause_held) log_line("co-op is on: this game's menus no longer pause it");
        field<uint8_t>(ui, kUiPaused) = 1;
        g_pause_held = true;
    } else if (g_pause_held) {
        field<uint8_t>(ui, kUiPaused) = 0;
        g_pause_held = false;
        log_line("co-op is over: this game's menus pause it again");
    }
}

uintptr_t ui_handler_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    hold_pause_off((char*)self - 0x20);
    start_guest_ui();
    keep_new_character();
    if (category == kUiCategory && type == kUiEnterFrontend && g_join_address[0] && !g_join_posted) {
        g_join_posted = true;
        log_line("the player entered the frontend: asking %s which campaign it plays", g_join_address);
        g_hello = kAskingHost;
        g_hello_next = GetTickCount64() + (ULONGLONG)(kJoinDelay * 1000) - 250;
        post_ui_tick(kJoinDelay);
    }
    ask_host();
    open_creator();
    if (!g_trace) return g_ui_handler(self, message);
    EnterCriticalSection(&g_lock);
    SeenMessage* seen = nullptr;
    for (int i = 0; i < g_ui_seen_count && !seen; i++)
        if (g_ui_seen[i].category == category && g_ui_seen[i].type == type) seen = &g_ui_seen[i];
    if (!seen && g_ui_seen_count < (int)(sizeof g_ui_seen / sizeof *g_ui_seen)) {
        seen = &g_ui_seen[g_ui_seen_count++];
        *seen = {category, type, 0};
    }
    if (seen && seen->count++ < kUiMessagesLogged)
        log_line("UI message %08x/%08x #%d (+0x28 %08x +0x2c %08x +0x30 %08x)", category, type, seen->count,
                 field<uint32_t>(message, 0x28), field<uint32_t>(message, 0x2C), field<uint32_t>(message, 0x30));
    LeaveCriticalSection(&g_lock);
    return g_ui_handler(self, message);
}

// The party portraits. The base game draws a spiked ring around the portrait of the member the player
// controls, and a lighter one around the ally the player is choosing as a spell's target. The DLL puts
// that second ring on the portrait of the member another player controls, so that each player sees
// whom the other one plays. The ally-target ring is one portrait at a time, so with more than one guest
// it marks the first; while the player really is choosing an ally the game's own ring wins.
const uintptr_t kPartyHudMethods = 0x141E5DF50;  // the client's party HUD controller
const int kPartyHudUpdateSlot = 4;
const uintptr_t kPartyHudUpdate = 0x14340C99A;   // (controller, seconds)
const uintptr_t kPartyHudOwner = 0x14341EA06;    // the party object the member lists hang off
const uintptr_t kPartyMembersSp = 0x14341F348;   // its vector of the members' weak references, in portrait order
const uintptr_t kPartyMembersMp = 0x1432889BF;   // the same in multiplayer (controller +0xF0 set)
const uintptr_t kUiSystem = 0x143A172E0;         // returns the UI system
const uint32_t kSelectedAsTarget = 0x29986B24;   // UI property: portrait index of the ally-target ring, -1 none
const uintptr_t kAllyTargetingType = 0x142D92BE0;  // UIAllyTargetingCompData: +0xDE set while choosing an ally
const int kChoosingAlly = 0xDE;
const int kCharacterDriver = 0x220;              // client character: the ClientPlayer that drives it
typedef void (*PartyHudUpdateFn)(void* self, float seconds);
PartyHudUpdateFn g_party_hud_update = nullptr;
int g_marked_portrait = -1;  // the ring the DLL last put, -1 none
bool g_ring_cleared = false;  // a refresh cleared the ring last frame: put it back now
bool g_was_choosing = false;
ULONGLONG g_marked_at = 0;

void* local_client_player() {
    char* client = *(char**)kClientGlobals;
    char* players = client ? field<char*>(client, 0x60) : nullptr;
    return players ? field<void*>(players, 0x2A0) : nullptr;
}

// A character's own face. Each character's appearance override component (ClientBWAppearanceOverride-
// Component) keeps a head override id (+0x88, from its spawn data or its blueprint: 0 for any
// Inquisitor, -1 for most others) and looks up the face record with that id (index byte 0) in the
// client's character-creation holder. A guest's character gets an id of its own and its record; the
// component's message listener (+0x38) then applies it again when told the appearance changed.
const uintptr_t kFindComponent = 0x143978F8B;      // (entity, type info): the entity's component of that type
const uintptr_t kAppearanceType = 0x142D3EA60;     // ClientBWAppearanceOverrideComponent
const uintptr_t kAppearanceMethods = 0x141E55B50;
const uintptr_t kAppearanceListener = 0x1433D6E54; // (component + 0x38, message): only the type (+0xC) is read
const int kAppearanceHeadId = 0x88;
const uint32_t kAppearanceCategory = 0x244E60FB, kAppearanceChanged = 0xDDF062CD;  // AppearanceOnAppearanceChangedMessage

bool wear_face(char* character, const Blob& face, int head_id) {
    char* component = (char*)((void* (*)(void*, const void*))kFindComponent)(character, (const void*)kAppearanceType);
    if (!component || *(uintptr_t*)component != kAppearanceMethods || !g_holder) return false;
    EnterCriticalSection(&g_lock);
    bool put = put_face_record(g_holder, face, head_id);
    LeaveCriticalSection(&g_lock);
    if (!put) return false;
    int before = field<int>(component, kAppearanceHeadId);
    field<int>(component, kAppearanceHeadId) = head_id;
    alignas(16) uint8_t message[0x40] = {};
    field<uint32_t>(message, 8) = kAppearanceCategory;
    field<uint32_t>(message, 0xC) = kAppearanceChanged;
    ((void (*)(void*, void*))kAppearanceListener)(component + 0x38, message);
    log_line("a character (%p) wears a face of its own: head id %d (was %d)", character, head_id, before);
    return true;
}

// A guest's body wears armor made for its own body. An item picks, for each of its parts, the look made
// for the creature that wears it (0x14325743C: ItemPartAppearance.OverridesRuntime, 0x28 bytes each,
// key at +0x20 = party member id, gender 1 male / 2 female, class, race). For the Inquisitor (member id
// 0) the gender and race come from the client's character-creation holder (+0x14 gender 0 male /
// 1 female, +0x18 race 0 human / 1 elf / 2 dwarf / 3 qunari), that is from the host's save character:
// a guest's human man got an elven woman's armor, stretched over his body, with a gap under his head.
// The two item classes whose collectors call the picker (EquipItemInstance and UpgradeItemInstance,
// method +0x80: (item, creature, out)) are hooked: for a client creature made from an Inquisitor
// blueprint ("..._inquisitor_<male|female>_<race>"), the holder carries the blueprint's gender and race
// while the item picks its looks. The host's own character has the holder's values anyway.
typedef uintptr_t (*CollectLooksFn)(void* item, void* creature, void* out);
const uintptr_t kEquipItemLooksEntry = 0x141DFCCE0, kEquipItemLooks = 0x143255E35;
const uintptr_t kUpgradeItemLooksEntry = 0x141DFCC40, kUpgradeItemLooks = 0x143255F98;
const uintptr_t kRealmParty = 0x143388486;          // (realm): the realm's party interface; its method 1 = the holder
const uintptr_t kClientCreatureMethods = 0x141E01F20;
const uintptr_t kBlueprintMethods = 0x141FF8580;    // the creature's blueprint (client creature +0x200), name at +0x10
const int kItemRealm = 0x28, kCreatureBlueprint = 0x200, kHolderGender = 0x14, kHolderRace = 0x18;
CollectLooksFn g_collect_equip_looks = nullptr, g_collect_upgrade_looks = nullptr;
void* g_looks_logged[8];
int g_looks_logged_count = 0;

// The gender and race an Inquisitor blueprint is made for, from its name.
bool blueprint_look(const char* name, int* gender, int* race) {
    const char* at = name ? strstr(name, "_inquisitor_") : nullptr;
    if (!at) return false;
    at += strlen("_inquisitor_");
    if (strncmp(at, "female_", 7) == 0) *gender = 1, at += 7;
    else if (strncmp(at, "male_", 5) == 0) *gender = 0, at += 5;
    else return false;
    const char* races[] = {"human", "elf", "dwarf", "qunari"};
    for (int i = 0; i < 4; i++)
        if (strncmp(at, races[i], strlen(races[i])) == 0) return *race = i, true;
    return false;
}

uintptr_t collect_looks(CollectLooksFn original, void* item, void* creature, void* out) {
    char* holder = nullptr;
    int gender, race;
    if (item && creature && field<int>(item, kItemRealm) == 0 && *(uintptr_t*)creature == kClientCreatureMethods) {
        char* blueprint = field<char*>(creature, kCreatureBlueprint);
        if (blueprint && *(uintptr_t*)blueprint == kBlueprintMethods &&
            blueprint_look(field<const char*>(blueprint, 0x10), &gender, &race)) {
            void* party = ((void* (*)(int))kRealmParty)(0);
            holder = party ? ((char* (*)(void*))(*(void***)party)[1])(party) : nullptr;
        }
    }
    if (!holder || (field<int>(holder, kHolderGender) == gender && field<int>(holder, kHolderRace) == race))
        return original(item, creature, out);
    int saved[2] = {field<int>(holder, kHolderGender), field<int>(holder, kHolderRace)};
    field<int>(holder, kHolderGender) = gender;
    field<int>(holder, kHolderRace) = race;
    uintptr_t result = original(item, creature, out);
    field<int>(holder, kHolderGender) = saved[0];
    field<int>(holder, kHolderRace) = saved[1];
    bool known = false;
    for (int i = 0; i < g_looks_logged_count && !known; i++) known = g_looks_logged[i] == creature;
    if (!known) {
        g_looks_logged[g_looks_logged_count < 8 ? g_looks_logged_count++ : 0] = creature;
        log_line("a character (%p) wears armor made for its own body (gender %d, race %d; the save's character: %d, %d)",
                 creature, gender, race, saved[0], saved[1]);
    }
    return result;
}

uintptr_t collect_equip_looks_hook(void* item, void* creature, void* out) {
    return collect_looks(g_collect_equip_looks, item, creature, out);
}

uintptr_t collect_upgrade_looks_hook(void* item, void* creature, void* out) {
    return collect_looks(g_collect_upgrade_looks, item, creature, out);
}

// --- The Character Record and Inventory screens with more than one player ---
// These screens show a paperdoll: the client sends the server's paperdoll managers (one per screen
// type, listener entries 0x141E46170 and 0x141E49F70) a request (PaperdollSpawnPaperdollMessage
// 38E42778/A459F355, then PaperdollInternalNext/Select 2BA593DF/582EA893, B80112FC, and acks 09F78184;
// +0x28 = the sender's connection, +0x40 = screen type, +0x44 = member id or step), and the managers
// answer with PaperdollInternalReadyToDisplay (09B03F9E), PaperdollInternalCharacterChanged (4F01F0EF),
// PaperdollPreCharacterChanged (1AA1DF0F) and PaperdollChangeRejected, which the server sends to every
// client (0x143B69BDE: per connection it asks the message's method +0x10 where it goes, 2 = not to
// clients). Each manager keeps one screen's state, and the game has a single player in mind:
// - every other client took the answers as its own (the host's camera moved to the paperdoll scene
//   when a guest opened its inventory): the host's DLL sends ReadyToDisplay, CharacterChanged and
//   ChangeRejected only to the connection that made the last request (PreCharacterChanged still goes
//   to everyone: the paperdoll's creatures are only made once every client has it);
// - two screens open at once made the managers mix the two players' creatures, and the host's game
//   crashed when the second one closed: a request from a player while another player's screen is
//   open waits (that player's screen shows the loading ring) until that screen closes. A screen is
//   open from its request until its game's HUD shows again (the host's own; a guest's game tells the
//   host every second, side kind kScreenState).
typedef uintptr_t (*PaperdollListenerFn)(void* self, void* message);
const uintptr_t kPaperdollListenerEntries[] = {0x141E46170, 0x141E49F70, 0x141E908C0, 0x141E83CB8};
const uintptr_t kPaperdollListeners[] = {0x14336C625, 0x14347A544, 0x1434D0E83, 0x1434D0CD7};
const char* const kPaperdollListenerNames[] = {"server record manager", "server paperdoll manager", "client paperdoll (internal)",
                                               "client paperdoll"};
const uint32_t kPaperdollCategory = 0x38E42778, kPaperdollInternal = 0x2BA593DF;
const uint32_t kPaperdollSpawn = 0xA459F355, kPaperdollNext = 0x582EA893, kPaperdollSelect = 0xB80112FC, kPaperdollAck = 0x09F78184;
const uint32_t kPaperdollReady = 0x09B03F9E, kPaperdollChanged = 0x4F01F0EF;
const uintptr_t kPaperdollSpawnMethods = 0x141EA6E90;
// The answers' method +0x10 (0x144EA9757: 1 = from the server to clients) in each one's table.
const uintptr_t kPaperdollAnswerTables[] = {0x141EA70F0, 0x141EA70A0, 0x141EA6FA0, 0x141EA6F50};
const uintptr_t kToClients = 0x144EA9757;
const uintptr_t kBroadcastAsks[] = {0x143B69C4C, 0x143B69C5A};  // return addresses in the server's send-to-all loop
const uintptr_t kResolveGhost = 0x143C6CC2A;     // (ghost reference): the entity + 0x80, or null
const uintptr_t kAskPaperdollMember = 0x1434D3E50;  // client: (paperdoll manager, member id) asks the server to show that member
PaperdollListenerFn g_paperdoll_listeners[4];
bool g_guest_requests_logged = false;
void* g_paperdoll_owner = nullptr;  // server: the connection whose screen the managers answer
void* g_paperdoll_selves[2][8];     // server: the listeners that get the requests
int g_paperdoll_self_counts[2] = {};

// Server: whose screen is open.
struct OpenScreen {
    void* connection;
    ULONGLONG since;
};
OpenScreen g_open_screens[8];
int g_open_screen_count = 0;
void* g_host_connection = nullptr;  // the host's own game's connection, once it asked for a screen
struct WaitingScreen {
    void* connection;
    int32_t type, member;
    void* extra;
    bool set;
};
WaitingScreen g_waiting_screen = {};

// A connection the server still lists (a guest's may be gone).
bool live_connection(void* connection) {
    char* globals = *(char**)kServerGlobals;
    char* connections = globals ? field<char*>(globals, 0x68) : nullptr;
    if (!connections || !connection) return false;
    for (void** at = field<void**>(connections, 0x3AA0); at < field<void**>(connections, 0x3AA8); at++)
        if (*at == connection) return true;
    return false;
}

bool screen_open_for_other(void* connection) {
    for (int i = 0; i < g_open_screen_count; i++)
        if (g_open_screens[i].connection != connection && live_connection(g_open_screens[i].connection)) return true;
    return false;
}

void mark_screen_open(void* connection) {
    for (int i = 0; i < g_open_screen_count; i++)
        if (g_open_screens[i].connection == connection) {
            g_open_screens[i].since = GetTickCount64();
            return;
        }
    if (g_open_screen_count < 8) g_open_screens[g_open_screen_count++] = {connection, GetTickCount64()};
}

template <int N>
uintptr_t paperdoll_listener_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8), type = field<uint32_t>(message, 0xC);
    if (g_trace)
        log_line("paperdoll: %s %p gets %08x/%08x +28 %p +40 %d +44 %d +48 %p +58 %d", kPaperdollListenerNames[N], self, category,
                 type, field<void*>(message, 0x28), field<int32_t>(message, 0x40), field<int32_t>(message, 0x44),
                 field<void*>(message, 0x48), field<int32_t>(message, 0x58));
    if (N >= 2 || g_paperdoll_native) return g_paperdoll_listeners[N](self, message);
    // A guest's game makes its own screen with its own character (see answer_my_screen): the server
    // makes paperdolls for the host's screens only.
    // (Only these messages carry the sender's connection at +0x28: the listeners also get others.)
    void* from = field<void*>(message, 0x28);
    bool request = (field<uint32_t>(message, 8) == kPaperdollCategory && field<uint32_t>(message, 0xC) == kPaperdollSpawn) ||
                   field<uint32_t>(message, 8) == kPaperdollInternal;
    if (request && from && live_connection(from) && find_guest(connection_player(from))) {
        if (!g_guest_requests_logged) log_line("paperdoll screens: a guest's request is left to its own game (connection %p)", from);
        g_guest_requests_logged = true;
        return 0;
    }
    bool known = false;
    for (int i = 0; i < g_paperdoll_self_counts[N] && !known; i++) known = g_paperdoll_selves[N][i] == self;
    if (!known && g_paperdoll_self_counts[N] < 8) g_paperdoll_selves[N][g_paperdoll_self_counts[N]++] = self;
    void* sender = field<void*>(message, 0x28);
    bool spawn = category == kPaperdollCategory && type == kPaperdollSpawn;
    bool step = category == kPaperdollInternal && (type == kPaperdollNext || type == kPaperdollSelect || type == kPaperdollAck);
    if (sender && (spawn || step) && screen_open_for_other(sender)) {
        // Another player's screen is open: this one waits (each listener gets the same request).
        if (spawn && !(g_waiting_screen.set && g_waiting_screen.connection == sender)) {
            g_waiting_screen = {sender, field<int32_t>(message, 0x40), field<int32_t>(message, 0x44), field<void*>(message, 0x48), true};
            log_line("paperdoll screens: connection %p asks for a screen (type %d) while another player's is open: it waits",
                     sender, g_waiting_screen.type);
        }
        return 0;
    }
    if (sender && spawn) {
        mark_screen_open(sender);
        if (!g_host_connection && !find_guest(connection_player(sender))) g_host_connection = sender;
    }
    if (sender && (spawn || (step && type != kPaperdollAck)) && sender != g_paperdoll_owner) {
        g_paperdoll_owner = sender;
        log_line("paperdoll screens: the server answers only connection %p now (screen type %d)", sender, field<int32_t>(message, 0x40));
    }
    return g_paperdoll_listeners[N](self, message);
}

// Server, every update: screens whose game shows its HUD again are closed; then a waiting request goes in.
void paperdoll_screens_update() {
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_open_screen_count; i++) {
        OpenScreen& screen = g_open_screens[i];
        bool closed = !live_connection(screen.connection);
        if (!closed && screen.connection == g_host_connection) {
            closed = g_hud_visible && now > screen.since + 500;
        } else if (!closed) {
            const sockaddr_in* peer = (const sockaddr_in*)((char*)screen.connection + kConnectionPeer);
            EnterCriticalSection(&g_lock);
            for (int k = 0; peer && k < g_peer_hud_count; k++)
                if (g_peer_huds[k].peer.sin_addr.s_addr == peer->sin_addr.s_addr && g_peer_huds[k].peer.sin_port == peer->sin_port)
                    closed = g_peer_huds[k].visible && g_peer_huds[k].at > screen.since + 1500;
            LeaveCriticalSection(&g_lock);
        }
        if (closed) g_open_screens[i--] = g_open_screens[--g_open_screen_count];
    }
    if (!g_waiting_screen.set) return;
    if (!live_connection(g_waiting_screen.connection)) {
        g_waiting_screen.set = false;
        return;
    }
    if (screen_open_for_other(g_waiting_screen.connection)) return;
    WaitingScreen waiting = g_waiting_screen;
    g_waiting_screen.set = false;
    alignas(16) uint8_t message[0x80] = {};
    field<uintptr_t>(message, 0) = kPaperdollSpawnMethods;
    field<uint32_t>(message, 8) = kPaperdollCategory;
    field<uint32_t>(message, 0xC) = kPaperdollSpawn;
    field<void*>(message, 0x28) = waiting.connection;
    field<int32_t>(message, 0x40) = waiting.type;
    field<int32_t>(message, 0x44) = waiting.member;
    field<void*>(message, 0x48) = waiting.extra;
    log_line("paperdoll screens: the other screen closed: connection %p gets its screen (type %d)", waiting.connection, waiting.type);
    for (int i = 0; i < g_paperdoll_self_counts[0]; i++) paperdoll_listener_hook<0>(g_paperdoll_selves[0][i], message);
    for (int i = 0; i < g_paperdoll_self_counts[1]; i++) paperdoll_listener_hook<1>(g_paperdoll_selves[1][i], message);
}

// Where a paperdoll answer goes. Reached through paperdoll_answer_thunk, which passes the caller's rdi:
// in the send-to-all loop, the connection being asked about.
extern "C" uint32_t paperdoll_answer_hook(void* message, void* connection, void* back) {
    if (g_paperdoll_native) return 1;
    bool asked = back == (void*)kBroadcastAsks[0] || back == (void*)kBroadcastAsks[1];
    uint32_t where = asked && g_paperdoll_owner && connection != g_paperdoll_owner ? 2 : 1;
    if (g_trace && asked)
        log_line("paperdoll answer %08x/%08x to %p (owner %p): %s", field<uint32_t>(message, 8), field<uint32_t>(message, 0xC),
                 connection, g_paperdoll_owner, where == 2 ? "kept back" : "sent");
    return where;
}
asm(".globl paperdoll_answer_thunk\n"
    "paperdoll_answer_thunk:\n"
    "    mov %rdi, %rdx\n"
    "    mov (%rsp), %r8\n"
    "    jmp paperdoll_answer_hook\n");
extern "C" void paperdoll_answer_thunk();

// Guest: the server says the screen is ready, or which member it shows, as soon as the host's game has
// the shown paperdoll creature; when the guest's game does not have it yet, the reference in the
// answer (ReadyToDisplay +0x58, CharacterChanged +0x48) is empty and the screen waits forever. The
// guest's DLL then asks again for the same member (as the screen's arrows do) a moment later, until the
// creature is there. ReadyToDisplay carries the members' ids (+0x48, count at -4) and the shown one's
// place (+0x50); CharacterChanged the shown place (+0x44).
struct Reselect {
    char* manager;
    int member;
    ULONGLONG due;
    int tries;
};
Reselect g_reselect = {};
int g_paperdoll_members[16];
int g_paperdoll_member_count = 0;

void note_client_paperdoll(char* manager);

uintptr_t client_paperdoll_hook(void* self, void* message) {
    if (g_trace) paperdoll_listener_hook<2>(self, message);
    else g_paperdoll_listeners[2](self, message);
    uint32_t type = field<uint32_t>(message, 0xC);
    if (field<uint32_t>(message, 8) != kPaperdollInternal || (type != kPaperdollReady && type != kPaperdollChanged)) return 0;
    char* manager = (char*)self - 0xC8;
    note_client_paperdoll(manager);
    if (g_host) return 0;
    int screen = ((int (*)(void*))(*(void***)manager)[0xC8 / 8])(manager);
    if (screen != field<int32_t>(message, 0x40)) return 0;
    int place;
    if (type == kPaperdollReady) {
        int* members = field<int*>(message, 0x48);
        uint32_t count = members ? (uint32_t)members[-1] : 0;
        g_paperdoll_member_count = count < 16 ? (int)count : 16;
        for (int i = 0; i < g_paperdoll_member_count; i++) g_paperdoll_members[i] = members[i];
        place = field<int32_t>(message, 0x50);
    } else {
        place = field<int32_t>(message, 0x44);
    }
    void* shown = ((void* (*)(void*))kResolveGhost)((char*)message + (type == kPaperdollReady ? 0x58 : 0x48));
    if (shown) {
        if (g_reselect.manager == manager) g_reselect = {};
        return 0;
    }
    int member = place >= 0 && place < g_paperdoll_member_count ? g_paperdoll_members[place] : -1;
    if (member < 0) return 0;
    int tries = g_reselect.manager == manager && g_reselect.member == member ? g_reselect.tries : 0;
    if (tries >= 12) {
        log_line("paperdoll: the shown creature never came (member %d)", member);
        g_reselect = {};
        return 0;
    }
    g_reselect = {manager, member, GetTickCount64() + 600, tries};
    return 0;
}

// Guest, from the party HUD's update (the client's thread).
void reselect_paperdoll() {
    if (!g_reselect.manager || GetTickCount64() < g_reselect.due) return;
    if (g_hud_visible) {  // the screen was closed
        g_reselect = {};
        return;
    }
    Reselect again = g_reselect;
    g_reselect.manager = nullptr;
    g_reselect.tries = again.tries + 1;
    log_line("paperdoll: the shown creature (member %d) was not here yet: asked for it again (%d)", again.member, again.tries + 1);
    ((void (*)(void*, int))kAskPaperdollMember)(again.manager, again.member);
    g_reselect.manager = again.manager;
    g_reselect.member = again.member;
    g_reselect.due = ~0ULL;  // until the answer comes
}

// Diagnostics (ANCHOR_TRACE): the character edits that reach the server (each creature's tactical
// brain listens, entry 0x141ED7038; behaviors D0B40D1F, ability usage D53D75AD, reset 8A3AAC28; +0x40
// ghost reference of the target creature).
typedef uintptr_t (*BrainListenerFn)(void* self, void* message);
const uintptr_t kBrainListenerEntry = 0x141ED7038, kBrainListener = 0x143651CF2;
BrainListenerFn g_brain_listener = nullptr;

uintptr_t brain_listener_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    if (type == 0xD0B40D1F || type == 0xD53D75AD || type == 0x8A3AAC28)
        log_line("character edit %08x from connection %p for brain %p (its creature %p): +40 %p +50 %08x +60 %d", type,
                 field<void*>(message, 0x28), self, field<void*>((char*)self - 0x40, 0), field<void*>(message, 0x40),
                 field<uint32_t>(message, 0x50), field<int32_t>(message, 0x60));
    return g_brain_listener(self, message);
}

// A blueprint entity's network state (ServerBlueprintEntity, method at 0x141FB2E30 / 0x141FB3E20 =
// 0x143B7B9BB(self, ?, stream, flags)) is written from the pointer just before the entity ([self - 8],
// then +0x18 → +0x40). For the level's blueprint entity that the paperdoll screens use it is empty, and a
// single-player game never sends it; with a guest that used the Inventory, the host's game crashed there
// once the host's own screen closed (twice, reading +0x18 of null). The state is then written as if
// that pointer led to an empty record.
typedef void (*BlueprintStateWriteFn)(void* self, void* other, void* stream, uint32_t flags);
const uintptr_t kBlueprintStateWriteEntries[2] = {0x141FB2E30, 0x141FB3E20};
const uintptr_t kBlueprintStateWrite = 0x143B7B9BB;
BlueprintStateWriteFn g_blueprint_state_write = nullptr;
alignas(16) uint8_t g_empty_blueprint_record[0x80] = {};
void* g_empty_blueprint_owner[4] = {nullptr, nullptr, nullptr, g_empty_blueprint_record};
bool g_empty_blueprint_logged = false;

void blueprint_state_write_hook(void* self, void* other, void* stream, uint32_t flags) {
    void** before = (void**)((char*)self - 8);
    if (!flags || *before) return g_blueprint_state_write(self, other, stream, flags);
    if (!g_empty_blueprint_logged) {
        g_empty_blueprint_logged = true;
        log_line("a blueprint entity (%p) without its record is sent to a client: sent as empty", self);
    }
    *before = g_empty_blueprint_owner;
    g_blueprint_state_write(self, other, stream, flags);
    *before = nullptr;
}

// Diagnostics (ANCHOR_TRACE): the sub-level bundle protocol. The server asks clients to load bundles
// (SubLevelToClientLoadRequestsMessage 67772B37/29A75D1A: +0x40 level, +0x45 flag, +0x48 requests of
// 0x38, count at -4) and waits for each one's SubLevelFromClientSubLevelLoadedMessage (9584DD06).
// Server listener entry 0x141FADF00 (0x143B5A072), client listener entry 0x141F65640 (0x1439A3EBC).
typedef uintptr_t (*SubLevelListenerFn)(void* self, void* message);
const uintptr_t kServerSubLevelEntry = 0x141FADF00, kServerSubLevel = 0x143B5A072;
const uintptr_t kClientSubLevelEntry = 0x141F65640, kClientSubLevel = 0x1439A3EBC;
SubLevelListenerFn g_server_sublevel = nullptr, g_client_sublevel = nullptr;

uintptr_t server_sublevel_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    if (field<uint32_t>(message, 8) == 0x67772B37)
        log_line("sub-levels: server gets %08x from connection %p: +40 %d +44 %08x +48 %p", type, field<void*>(message, 0x28),
                 field<int32_t>(message, 0x40), field<uint32_t>(message, 0x44), field<void*>(message, 0x48));
    return g_server_sublevel(self, message);
}

uintptr_t client_sublevel_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    if (field<uint32_t>(message, 8) == 0x67772B37) {
        char* requests = field<char*>(message, 0x48);
        log_line("sub-levels: client gets %08x: +40 %d +44 %02x %02x, %d requests", type, field<int32_t>(message, 0x40),
                 field<uint8_t>(message, 0x44), field<uint8_t>(message, 0x45), requests && type == 0x29A75D1A ? *(int*)(requests - 4) : -1);
    }
    return g_client_sublevel(self, message);
}

// Diagnostics (ANCHOR_TRACE): how the campaign's server is made. The object that holds the server
// (+0x48; two classes, tables 0x141D5E1B0 and 0x141D5E410) fills a ServerSpawnInfo in its method 2
// (0x142EDFC73, or 0x142EDFC24 which calls it) and makes the server from it (0x143B54ECB). Kyber's SDK
// for a later Frostbite has the layout: fileSystem, damageArbitrator, playerManager, levelSetup,
// tickFrequency (+0x20, as here), then the bytes isSinglePlayer, isLocalHost, isDedicated, isEncrypted,
// isCoop, isMenu, keepResources. The DLL logs the whole info before and after.
typedef uintptr_t (*MakeServerFn)(void* holder, void* info);
const uintptr_t kMakeServerEntries[2] = {0x141D5E1C0, 0x141D5E420};
const uintptr_t kMakeServers[2] = {0x142EDFC73, 0x142EDFC24};
MakeServerFn g_make_servers[2] = {};

void log_block(const char* what, const void* at, int size) {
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
char g_spawn_flags[64] = "";

void override_spawn_flags(char* info) {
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
TrafficCount g_traffic[1024];
volatile LONG g_traffic_lock = 0;
bool g_traffic_on = false;
ULONGLONG g_traffic_report_at = 0;

void count_traffic(void* message, uint8_t direction) {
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
PlotListenerFn g_plot_listener = nullptr;
int g_plot_disarmed = 0;

void plot_watcher_nothing(void*, void*) {}

void disarm_dead_plot_watchers(char* listener) {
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

uintptr_t plot_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 8) == kPlotCategory && field<uint32_t>(message, 0xC) == kPlotFlagUpdate)
        disarm_dead_plot_watchers((char*)self);
    return g_plot_listener(self, message);
}

void watch_plot_flags() {
    g_plot_listener = (PlotListenerFn)kPlotListener;
    if (((uintptr_t*)kPlotListenerMethods)[0] != kPlotListener || !replace_method(kPlotListenerMethods, 0, (void*)plot_listener_hook))
        log_line("cannot watch the plot flags: a guest may crash on the first flag change");
}

void watch_traffic() {
    int hooked = 0;
    for (const TrafficTable& t : kTrafficTables) {
        uintptr_t expected = t.direction == 1 ? 0x144EA9757 : 0x144E808D0;
        if (((uintptr_t*)t.table)[2] != expected) continue;
        if (replace_method(t.table, 2, t.direction == 1 ? (void*)traffic_to_clients : (void*)traffic_to_server)) hooked++;
    }
    g_traffic_on = hooked > 0;
    log_line("traffic: watching %d of %d network message types", hooked, (int)(sizeof kTrafficTables / sizeof kTrafficTables[0]));
}

// Diagnostics (ANCHOR_TRACE, host): the events that reach the paperdoll managers' entity (table
// 0x141E46370, entry 5 = 0x143367F0D): OnSpawned (C2311CDE) with the preview character, OnUnspawned
// (4AFB2385). For each, the busy record manager's pool after the event.
typedef uintptr_t (*PaperdollEventFn)(void* entity, void* event);
const uintptr_t kPaperdollEventMethods = 0x141E46370, kPaperdollEvent = 0x143367F0D;
PaperdollEventFn g_paperdoll_event = nullptr;

void log_paperdoll_pools(const char* when) {
    for (uintptr_t global : kRecordManagerGlobals) {
        char* inner = *(char**)global;
        char* manager = inner ? inner - 0x4B0 : nullptr;
        if (!manager || !field<uint8_t>(manager, 0x4A0)) continue;
        char line[400];
        int used = 0;
        for (char* at = field<char*>(manager, 0x2F0); at && at < field<char*>(manager, 0x2F8) && used < 360; at += 0x18) {
            char* entry = field<char*>(at, 0);
            used += snprintf(line + used, sizeof line - used, " [state %d serial %d member %d creature %p]", field<int32_t>(at, 0x10),
                             field<int32_t>(at, 0xC), entry ? field<int32_t>(entry, 0x10) : -1, entry ? field<void*>(entry, 0) : nullptr);
        }
        log_line("  %s: record manager %p pool%s", when, manager, line);
    }
}

// Diagnostics (ANCHOR_TRACE, host): in which step of the party update (or between two) the busy
// record managers' pool changes.
char g_paperdoll_pool_seen[600] = "";

void watch_paperdoll_step(const char* step) {
    if (!g_trace) return;
    char text[600];
    int used = 0;
    for (uintptr_t global : kRecordManagerGlobals) {
        char* inner = *(char**)global;
        char* manager = inner ? inner - 0x4B0 : nullptr;
        if (!manager || !field<uint8_t>(manager, 0x4A0)) continue;
        used += snprintf(text + used, sizeof text - used, " %p:", manager);
        for (char* at = field<char*>(manager, 0x2F0); at && at < field<char*>(manager, 0x2F8) && used < 540; at += 0x18) {
            char* entry = field<char*>(at, 0);
            used += snprintf(text + used, sizeof text - used, " [%d %d %p]", field<int32_t>(at, 0x10), field<int32_t>(at, 0xC),
                             entry ? field<void*>(entry, 0) : nullptr);
        }
    }
    text[used] = 0;
    if (strcmp(text, g_paperdoll_pool_seen) == 0) return;
    strcpy(g_paperdoll_pool_seen, text);
    log_line("paperdoll pool (state serial creature) changed in %s:%s", step, used ? text : " no screen");
}

uintptr_t paperdoll_event_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    uintptr_t result = g_paperdoll_event(entity, event);
    log_line("paperdoll entity %p gets event %08x", entity, id);
    log_paperdoll_pools("after it");
    return result;
}

// Event syncs (EventSyncEntity): the server sends an event to its clients and fires the entity's output
// when a client says the event reached it (EventSyncReachedClientMessage, category "EventSync": +0x28
// the sender's connection, +0x40 data, +0x48 the entity's ghost reference, +0x58 bus; server listener
// table 0x141FB3AD0, entry 0x143B7F639). It fires once for each client that answers. The campaign's
// content expects one client, so with a guest connected some outputs fired twice: the paperdoll scene's
// "Start" (0x143367E7C) reset the record manager right after it had made the preview character, and
// the host's screen then waited forever for a character that never came. As Kyber filters event syncs
// from clients, the host leaves its guests' answers out: each event fires once, on the host's answer.
const uintptr_t kEventSyncListenerMethods = 0x141FB3AD0, kEventSyncListener = 0x143B7F639;
const uint32_t kEventSyncCategory = 0xF65C75AE, kEventSyncReached = 0x458F8B20;
PaperdollListenerFn g_event_sync_listener = nullptr;
int g_event_syncs_dropped = 0;

uintptr_t event_sync_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 8) == kEventSyncCategory && field<uint32_t>(message, 0xC) == kEventSyncReached) {
        void* from = field<void*>(message, 0x28);
        if (from && live_connection(from) && find_guest(connection_player(from))) {
            if (g_event_syncs_dropped++ < 40)
                log_line("an event sync a guest reached is left to the host's own (data %08x, bus %08x)", field<uint32_t>(message, 0x40),
                         field<uint32_t>(message, 0x58));
            return 0;
        }
    }
    return g_event_sync_listener(self, message);
}

// Saving and loading stay with the host: the campaign server saves the whole world, and a guest's game
// has no server of its own.
// - Pause menu. On PC it is the system menu (UISystemMenuScreenAsset, flow GLO_SystemMenu: Character
//   Record, Inventory, Quest Map, Journal, Codex, Save, Load, Options, Exit to Menu; each element has
//   SinglePlayerOnly and a list of locks {reason, text, plot flag}), run by the component UIMenuOptionsComp
//   (table 0x141E89290). When it opens (UI event 7C623AC8), the component asks "can I save?" with
//   SaveGameClientRequestCanSaveMessage (category "SaveGame" 39AD472A, type 3EE85564, +0x28 request id,
//   kept at component+0x2F0): a local message that the save manager (table 0x141E79020, listener
//   0x14349E5A2, made with the server) answers with SaveGameServerReplyRequestCanSaveMessage (394396AA,
//   +0x28 request id, +0x2C reason). Only that answer builds the list: the component's listener (at +0xD0,
//   table 0x141E89308, 0x1434EE801) keeps the reason at +0x2F4 and queues the builder (0x1434F0544 ->
//   0x1434F3D76; elements marked SinglePlayerOnly are left out when 0x1430CBA6A says the game is
//   multiplayer, which it does not on a guest). So a guest, which has no save manager, saw an empty menu.
//   The reason picks the locked elements (0x1434E9F0E): 0 none, 1 unspecified, 2 save or load in progress,
//   3 player dead, 4 in combat, 5 paused. The guest's game answers its own menu with reason 2, the one
//   that locks both Save and Load. That lock's text says "A save/load operation is already in progress.",
//   so the guest's DLL changes it in its own copy of the menu's asset: Save shows the text of the
//   unspecified reason ("The game cannot save currently.", string 0x43B06), Load only the padlock. The
//   asset is found by its flow name (0x1434D918F, "GLO_SystemMenu"). The radial hero menu (UIHeroMenuScreenAsset, screen 0x141EB0190,
//   listener at +0x2D0 = 0x143597A38, request id at +0x2DC, builder 0x14359455B) asks the same way; it is
//   not the PC menu, but it is answered too.
// - Server: a guest's game could still ask the host's server to save or load (SaveGameBeginSaveFromUIMessage,
//   SaveGameBeginSaveMessage, LoadGameBeginLoadMessage... go to the server). The save listeners (the save
//   manager's, and the server save entity's 0x143C0559B) leave out every SaveGame and LoadGame message
//   that a guest's connection sent (+0x28, as in the other network messages).
struct MenuListener {
    uintptr_t methods, original;
    int request_id;  // where the listener keeps the id of its "can I save?" request
};
const MenuListener kMenuListeners[2] = {
    {0x141E89308, 0x1434EE801, 0x220},  // UIMenuOptionsComp + 0xD0: the PC pause menu
    {0x141EB0290, 0x143597A38, 0xC},    // the radial hero menu's screen + 0x2D0
};
const uintptr_t kSaveListenerMethods[2] = {0x141E790E0, 0x141FCE3E0}, kSaveListeners[2] = {0x14349E5A2, 0x143C0559B};
const uint32_t kSaveGameCategory = 0x39AD472A, kLoadGameCategory = 0x832EE7AD;
const uint32_t kCanSaveRequest = 0x3EE85564, kCanSaveReply = 0x394396AA;
const uint8_t kGuestSaveReason = 2;  // "save or load in progress": both Save and Load lock on it
PaperdollListenerFn g_menu_listeners[2] = {}, g_save_listeners[2] = {};
int g_guest_saves_dropped = 0, g_menu_answers = 0;

// Menu assets: the elements' array (count at -4), each element's size, and in each element the id
// (char*) and the locks' array (HeroMenuItemLockEntry, 0x18 bytes: +0 reason, +4 text, +8 plot flag).
struct MenuAsset {
    int elements, element_size, id, locks;
};
const MenuAsset kMenuAssets[2] = {
    {0x78, 0x20, 8, 0x10},  // UISystemMenuScreenAsset (UISystemMenuListData)
    {0x88, 0x28, 8, 0x18},  // UIHeroMenuScreenAsset (UIHeroMenuListData)
};
const uintptr_t kFindSystemMenu = 0x1434D918F;
const uint32_t kLockSaveLoadInProgress = 1, kCannotSaveText = 0x43B06;
typedef void* (*FindSystemMenuFn)(const char* flow);
typedef void* (*ScreenAssetFn)(void* screen);

// The Save and Load elements' "save or load in progress" lock gets the texts the guest sees.
void retext_save_locks(int menu, void* listener) {
    char* asset = nullptr;
    if (menu == 0) {
        asset = (char*)((FindSystemMenuFn)kFindSystemMenu)("GLO_SystemMenu");
    } else {
        void* screen = (char*)listener - 0x2D0;
        asset = (char*)((ScreenAssetFn)(*(void***)screen)[0x60 / 8])(screen);
    }
    char* elements = asset ? field<char*>(asset, kMenuAssets[menu].elements) : nullptr;
    uint32_t count = elements ? field<uint32_t>(elements, -4) : 0;
    for (uint32_t i = 0; i < count; i++) {
        char* element = elements + i * kMenuAssets[menu].element_size;
        const char* id = field<const char*>(element, kMenuAssets[menu].id);
        bool save = id && !strcmp(id, "ID_SAVE"), load = id && !strcmp(id, "ID_LOAD");
        if (!save && !load) continue;
        char* locks = field<char*>(element, kMenuAssets[menu].locks);
        uint32_t lock_count = locks ? field<uint32_t>(locks, -4) : 0;
        for (uint32_t j = 0; j < lock_count; j++)
            if (field<uint32_t>(locks + j * 0x18, 0) == kLockSaveLoadInProgress) field<uint32_t>(locks + j * 0x18, 4) = save ? kCannotSaveText : 0;
    }
}

template <int N>
uintptr_t menu_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 8) == kSaveGameCategory && field<uint32_t>(message, 0xC) == kCanSaveRequest &&
        field<uint32_t>(message, 0x28) == field<uint32_t>(self, kMenuListeners[N].request_id)) {
        retext_save_locks(N, self);
        alignas(16) unsigned char reply[0x30];
        memcpy(reply, message, sizeof reply);
        field<uint32_t>(reply, 0xC) = kCanSaveReply;
        field<uint32_t>(reply, 0x2C) = kGuestSaveReason;
        if (g_menu_answers++ < 20) log_line("pause menu (%d): your game answers it, Save and Load locked (saving is the host's)", N);
        return g_menu_listeners[N](self, reply);
    }
    return g_menu_listeners[N](self, message);
}

template <int N>
uintptr_t save_listener_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8);
    if (category == kSaveGameCategory || category == kLoadGameCategory) {
        void* from = field<void*>(message, 0x28);
        if (from && live_connection(from) && find_guest(connection_player(from))) {
            if (g_guest_saves_dropped++ < 40)
                log_line("a guest asked the server to save or load (%08x/%08x): left out, saving is the host's", category,
                         field<uint32_t>(message, 0xC));
            return 0;
        }
    }
    return g_save_listeners[N](self, message);
}

void watch_saves(bool host) {
    if (!host) {
        void* menu_hooks[2] = {(void*)menu_listener_hook<0>, (void*)menu_listener_hook<1>};
        for (int i = 0; i < 2; i++) {
            const MenuListener& menu = kMenuListeners[i];
            g_menu_listeners[i] = (PaperdollListenerFn)menu.original;
            if (((uintptr_t*)menu.methods)[0] != menu.original || !replace_method(menu.methods, 0, menu_hooks[i]))
                log_line("cannot answer the pause menu (%d): it stays empty", i);
        }
        return;
    }
    void* hooks[2] = {(void*)save_listener_hook<0>, (void*)save_listener_hook<1>};
    for (int i = 0; i < 2; i++) {
        g_save_listeners[i] = (PaperdollListenerFn)kSaveListeners[i];
        if (((uintptr_t*)kSaveListenerMethods[i])[0] != kSaveListeners[i] || !replace_method(kSaveListenerMethods[i], 0, hooks[i]))
            log_line("cannot watch the save listener %d: a guest could make the host save or load", i);
    }
}

// The party's backpack. Each human server player has an inventory (BWInventory, server class table
// 0x141E3B3B0) at [player + [0x142655070] + 0x38]; the host's (the first human's, 0x143BA4171) holds the
// party's items, which is where loot goes; a guest's starts empty and stays so. Items are kept in an EASTL
// tree at +0x18 (anchor +0x20: +0 rightmost, +8 leftmost, +0x10 root; size +0x38; node: +0 right, +8
// left, +0x10 parent with the colour in the low bit, +0x18 item id = item +0x2C, +0x20 item). Changes
// queue 8-byte operations {type, item id} at +0xB0..+0xC0 (1 item added or changed, 2 removed, 3 clear;
// 0x143344CC6 queues a full sync), and method 0 (0x14334748B) writes the queue into a bit stream
// (0x14333922F per operation: 3-bit type, then for 1 the item as the network writes it, 0x1432633D0)
// and empties it. That stream reaches only the host's own client, whose backpack (BWInventory, table
// 0x141E3B360, at [local player + [0x1426577D0] + 0x30]) reads it with method 1 (0x143343AD5: operations
// until type 0, each by 0x143338190; type 1 makes a client item, 0x1432533A8, and replaces the one with
// its id). A guest's game therefore had an empty backpack (0/60).
//
// The host's DLL, on the server's thread, writes each item of the party's backpack with the game's own
// operation writer into a bit stream of its own (operation 1 and the end), and keeps the records as a
// snapshot that it sends to its guests (see kBackpack). A guest's DLL, on its game's thread, puts the
// differences into its own backpack with the game's reader: a removal for each item no longer there
// and the record of each item that is new or changed, so a screen that shows the backpack keeps its items.
// Bit streams: an object of 0x1A0 bytes made by 0x14303A16D (object, arena, 0) and freed by 0x14303A9AA;
// its reader at +0 takes a buffer with 0x14303EBA0 (reader, bytes, bits, 0), its writer at +0x80 with
// 0x14303EC30 (writer, bytes, size, 0). Both keep the bits in big-endian 32-bit words, most significant
// bit first; the writer keeps the word it is filling at +0x28 (address +0x30, bit count +0x1C, overflow
// flag +0x38).
const uintptr_t kServerPlayerExtension = 0x142655070, kClientPlayerExtension = 0x1426577D0;  // u32 offsets
const uintptr_t kServerInventoryMethods = 0x141E3B3B0, kClientInventoryMethods = 0x141E3B360;
const uintptr_t kInventoryWriteOperation = 0x14333922F;  // (inventory, {type, id}, writer)
const uintptr_t kStreamMake = 0x14303A16D, kStreamFree = 0x14303A9AA, kStreamArena = 0x1426C7E70;
const uintptr_t kStreamReadFrom = 0x14303EBA0, kStreamWriteTo = 0x14303EC30;
const int kStreamSize = 0x400;     // more than the object needs
const int kStreamWriter = 0x80;
const uint32_t kItemRecordMax = 16384;
typedef void (*StreamMakeFn)(void* stream, void* arena, int packers);
typedef void (*StreamFreeFn)(void* stream);
typedef void (*StreamBufferFn)(void* stream, void* bytes, uint32_t size, uintptr_t unknown);
typedef void (*WriteOperationFn)(void* inventory, const uint32_t* operation, void* writer);
typedef void (*ReadOperationsFn)(void* inventory, void* reader);
ULONGLONG g_backpack_built_at = 0;
int g_backpack_logs = 0;

char* party_backpack() {
    void* players = server_globals() ? field<void*>(server_globals(), 0x60) : nullptr;
    char* host = players ? (char*)((void* (*)(void*))kFirstHuman)(players) : nullptr;
    char* inventory = host ? field<char*>(host, *(uint32_t*)kServerPlayerExtension + 0x38) : nullptr;
    return inventory && field<uintptr_t>(inventory, 0) == kServerInventoryMethods ? inventory : nullptr;
}

char* client_backpack() {
    char* player = (char*)local_client_player();
    char* inventory = player ? field<char*>(player, *(uint32_t*)kClientPlayerExtension + 0x30) : nullptr;
    return inventory && field<uintptr_t>(inventory, 0) == kClientInventoryMethods ? inventory : nullptr;
}

// In-order walk of an inventory's item tree.
char* first_item_node(char* inventory) {
    char* node = field<char*>(inventory, 0x28);
    return node == inventory + 0x20 ? nullptr : node;
}

char* next_item_node(char* inventory, char* node) {
    char* anchor = inventory + 0x20;
    char* right = field<char*>(node, 0);
    if (right) {
        node = right;
        while (field<char*>(node, 8)) node = field<char*>(node, 8);
        return node;
    }
    char* parent = (char*)(field<uintptr_t>(node, 0x10) & ~(uintptr_t)1);
    while (parent != anchor && field<char*>(parent, 0) == node) {
        node = parent;
        parent = (char*)(field<uintptr_t>(node, 0x10) & ~(uintptr_t)1);
    }
    return parent == anchor ? nullptr : parent;
}

// Host, on the server's thread: one item's record (operation 1, then the end) into `out`; its size, or 0.
uint32_t write_item_record(char* inventory, uint32_t id, char* stream, char* out) {
    char* writer = stream + kStreamWriter;
    memset(out, 0, kItemRecordMax);
    ((StreamBufferFn)kStreamWriteTo)(writer, out, kItemRecordMax, 0);
    uint32_t operation[2] = {1, id}, end[2] = {0, 0};
    ((WriteOperationFn)kInventoryWriteOperation)(inventory, operation, writer);
    ((WriteOperationFn)kInventoryWriteOperation)(inventory, end, writer);
    if (field<uint8_t>(writer, 0x38)) return 0;
    uint32_t bits = field<uint32_t>(writer, 0x1C);
    if (bits & 31) *field<uint32_t*>(writer, 0x30) = _byteswap_ulong(field<uint32_t>(writer, 0x28));
    return (bits + 31) / 32 * 4;
}

// Host, on the server's thread, every second while a guest plays: a new snapshot when the backpack changed.
void build_backpack() {
    ULONGLONG now = GetTickCount64();
    if (!g_guest_count || now < g_backpack_built_at + 1000) return;
    g_backpack_built_at = now;
    char* inventory = party_backpack();
    if (!inventory) return;
    alignas(16) static char stream[kStreamSize];
    static char record[kItemRecordMax];
    uint32_t capacity = 64 * 1024, size = 4, count = 0;
    char* snapshot = (char*)malloc(capacity);
    if (!snapshot) return;
    memset(stream, 0, sizeof stream);
    ((StreamMakeFn)kStreamMake)(stream, (void*)kStreamArena, 0);
    bool whole = true;
    for (char* node = first_item_node(inventory); node && whole; node = next_item_node(inventory, node)) {
        uint32_t id = field<uint32_t>(node, 0x18);
        uint32_t length = write_item_record(inventory, id, stream, record);
        if (!length) continue;  // an item the network cannot write
        while (size + 8 + length > capacity) {
            char* bigger = capacity < kBackpackMax ? (char*)realloc(snapshot, capacity * 2) : nullptr;
            if (!bigger) {
                whole = false;
                break;
            }
            snapshot = bigger;
            capacity *= 2;
        }
        if (!whole) break;
        memcpy(snapshot + size, &id, 4);
        memcpy(snapshot + size + 4, &length, 4);
        memcpy(snapshot + size + 8, record, length);
        size += 8 + length;
        count++;
    }
    ((StreamFreeFn)kStreamFree)(stream);
    memcpy(snapshot, &count, 4);
    if (!whole) {
        if (g_backpack_logs++ < 10) log_line("backpack: too large to send (%u items so far)", count);
        free(snapshot);
        return;
    }
    EnterCriticalSection(&g_lock);
    if (g_backpack.ready && g_backpack.size == size && memcmp(g_backpack.data, snapshot, size) == 0) {
        free(snapshot);
    } else {
        free(g_backpack.data);
        g_backpack.data = snapshot;
        g_backpack.size = size;
        g_backpack.version++;
        g_backpack.ready = true;
        if (g_backpack_logs++ < 30)
            log_line("backpack: version %u for the guests, %u of %llu items, %u bytes", g_backpack.version, count,
                     (unsigned long long)field<uint64_t>(inventory, 0x38), size);
    }
    LeaveCriticalSection(&g_lock);
}

// Guest, on the game's thread: reads operations from `bytes` into the backpack.
void read_into_backpack(char* inventory, char* bytes, uint32_t size) {
    alignas(16) static char stream[kStreamSize];
    memset(stream, 0, sizeof stream);
    ((StreamMakeFn)kStreamMake)(stream, (void*)kStreamArena, 0);
    ((StreamBufferFn)kStreamReadFrom)(stream, bytes, size * 8, 0);
    ((ReadOperationsFn)(field<void**>(inventory, 0)[1]))(inventory, stream);
    ((StreamFreeFn)kStreamFree)(stream);
}

// A snapshot's record for an id, or null.
const char* find_record(const Backpack& snapshot, uint32_t id, uint32_t* length) {
    if (!snapshot.data || snapshot.size < 4) return nullptr;
    uint32_t count, at = 4;
    memcpy(&count, snapshot.data, 4);
    for (uint32_t i = 0; i < count && at + 8 <= snapshot.size; i++) {
        uint32_t item, size;
        memcpy(&item, snapshot.data + at, 4);
        memcpy(&size, snapshot.data + at + 4, 4);
        if (item == id) {
            *length = size;
            return snapshot.data + at + 8;
        }
        at += 8 + size;
    }
    return nullptr;
}

Backpack g_backpack_applied;  // guest: the snapshot its backpack holds
int g_backpack_applies = 0;

// A guest's game has no plot flags (the plot system lives with the server), and its client's plot
// manager ([0x142AC8D98]) is null. The Inventory screen asks, for an item that can be equipped, whether
// InventoryConfiguration's DisableEquip plot condition holds (0x1435BD0DB -> evaluator 0x14404B222:
// condition +0x08 kind, 1 a plot flag and 2 a condition object, both asked of that manager; +0x1C the
// value that makes it hold), so that crashed the guest once its backpack had items. With kind 0 the
// evaluator takes the flag as unset, as it does for any condition without a flag: the guest's DLL
// gives its own settings' DisableEquip that kind.
const uintptr_t kSettingsRegistry = 0x142916C80, kFindSettings = 0x1430524BD, kInventoryConfigurationType = 0x142D67060;
const int kDisableEquipCondition = 0x58;
bool g_equip_condition_cleared = false;

void clear_equip_condition() {
    if (g_equip_condition_cleared) return;
    void* registry = *(void**)kSettingsRegistry;
    char* configuration = registry ? (char*)((void* (*)(void*, void*))kFindSettings)(registry, (void*)kInventoryConfigurationType) : nullptr;
    if (!configuration) return;
    g_equip_condition_cleared = true;
    uint32_t& kind = field<uint32_t>(configuration, kDisableEquipCondition + 8);
    log_line("backpack: the equip plot condition (kind %u, holds at %u) is taken as unset on your game", kind,
             field<uint8_t>(configuration, kDisableEquipCondition + 0x1C));
    kind = 0;
}

// Guest, on the game's thread: puts a complete snapshot into its backpack, as differences.
char* g_backpack_inventory = nullptr;  // guest: the backpack the snapshots went into

void apply_backpack() {
    clear_equip_condition();
    char* inventory = client_backpack();
    if (!inventory) return;
    if (inventory != g_backpack_inventory) {
        // A new level (or a new connection) made a new, empty backpack: start again from the whole snapshot.
        g_backpack_inventory = inventory;
        EnterCriticalSection(&g_lock);
        g_backpack_have = 0;
        free(g_backpack.data);
        g_backpack = {};
        LeaveCriticalSection(&g_lock);
        free(g_backpack_applied.data);
        g_backpack_applied = {};
    }
    Backpack snapshot = {};
    EnterCriticalSection(&g_lock);
    if (g_backpack_pending.ready) {
        snapshot = g_backpack_pending;
        g_backpack_pending = {};
    }
    LeaveCriticalSection(&g_lock);
    if (!snapshot.ready) return;
    // Items the backpack has that the snapshot has not: a removal each (operation 2, the id, the end).
    uint32_t gone[512], gone_count = 0, length = 0;
    for (char* node = first_item_node(inventory); node && gone_count < 512; node = next_item_node(inventory, node)) {
        uint32_t id = field<uint32_t>(node, 0x18);
        if (!find_record(snapshot, id, &length)) gone[gone_count++] = id;
    }
    for (uint32_t i = 0; i < gone_count; i++) {
        uint32_t words[2] = {_byteswap_ulong((2u << 29) | (gone[i] >> 3)), _byteswap_ulong((gone[i] & 7) << 29)};
        read_into_backpack(inventory, (char*)words, sizeof words);
    }
    // Items that are new or changed: their records.
    uint32_t count = 0, at = 4, changed = 0;
    memcpy(&count, snapshot.data, 4);
    for (uint32_t i = 0; i < count && at + 8 <= snapshot.size; i++) {
        uint32_t id, size, before = 0;
        memcpy(&id, snapshot.data + at, 4);
        memcpy(&size, snapshot.data + at + 4, 4);
        if (at + 8 + size > snapshot.size) break;
        char* record = snapshot.data + at + 8;
        const char* old = find_record(g_backpack_applied, id, &before);
        bool present = false;
        for (char* node = first_item_node(inventory); node && !present; node = next_item_node(inventory, node))
            present = field<uint32_t>(node, 0x18) == id;
        if (!present || !old || before != size || memcmp(old, record, size) != 0) {
            read_into_backpack(inventory, record, size);
            changed++;
        }
        at += 8 + size;
    }
    if (g_backpack_applies++ < 30)
        log_line("backpack: version %u in your game: %u items, %u new or changed, %u gone (now %llu)", snapshot.version, count,
                 changed, gone_count, (unsigned long long)field<uint64_t>(inventory, 0x38));
    free(g_backpack_applied.data);
    g_backpack_applied = snapshot;
}

// Host: a guest's item requests (equip, upgrade, destroy, mark to sell, new flags, potions) reach the
// server's item manager (listener at manager +0x120, table 0x141DFD4B0, 0x14325CA0F), which finds the
// items in the sending player's inventory (0x14333D9D0). For a guest that is its own, empty one: while
// the manager handles a guest's message, the guest's player keeps the party's backpack instead.
const uintptr_t kItemListenerMethods = 0x141DFD4B0, kItemListener = 0x14325CA0F;
PaperdollListenerFn g_item_listener = nullptr;
int g_item_requests_logged = 0;

uintptr_t item_listener_hook(void* self, void* message) {
    void* from = field<void*>(message, 0x28);
    char* player = from && live_connection(from) ? (char*)connection_player(from) : nullptr;
    char* party = player && find_guest(player) ? party_backpack() : nullptr;
    char** own = party ? (char**)(player + *(uint32_t*)kServerPlayerExtension + 0x38) : nullptr;
    if (!own || !*own || *own == party) return g_item_listener(self, message);
    if (g_item_requests_logged++ < 40)
        log_line("backpack: a guest's item request %08x/%08x uses the party's backpack", field<uint32_t>(message, 8),
                 field<uint32_t>(message, 0xC));
    char* kept = *own;
    *own = party;
    uintptr_t result = g_item_listener(self, message);
    *own = kept;
    return result;
}

// Diagnostics (ANCHOR_TRACE, host): who writes which inventory into a stream.
typedef uintptr_t (*InventoryWriteFn)(void* inventory, void* stream);
const uintptr_t kServerInventoryWrite = 0x14334748B;
InventoryWriteFn g_server_inventory_write = nullptr;
struct InventoryWriter {
    void* inventory;
    void* back;
};
InventoryWriter g_inventory_writers[16];
int g_inventory_writer_count = 0;

uintptr_t server_inventory_write_hook(void* inventory, void* stream) {
    void* back = __builtin_return_address(0);
    bool known = false;
    for (int i = 0; i < g_inventory_writer_count && !known; i++)
        known = g_inventory_writers[i].inventory == inventory && g_inventory_writers[i].back == back;
    if (!known && g_inventory_writer_count < 16) {
        g_inventory_writers[g_inventory_writer_count++] = {inventory, back};
        uintptr_t queued = (field<uintptr_t>(inventory, 0xB8) - field<uintptr_t>(inventory, 0xB0)) / 8;
        log_line("inventory %p (%llu items, %llu queued) is written into stream %p from %p", inventory,
                 (unsigned long long)field<uint64_t>(inventory, 0x38), (unsigned long long)queued, stream, back);
        CONTEXT here = {};
        RtlCaptureContext(&here);
        log_unwound(&here);
    }
    return g_server_inventory_write(inventory, stream);
}

void watch_inventories(bool host) {
    if (!host) return;
    g_item_listener = (PaperdollListenerFn)kItemListener;
    if (((uintptr_t*)kItemListenerMethods)[0] != kItemListener || !replace_method(kItemListenerMethods, 0, (void*)item_listener_hook))
        log_line("cannot reach the item requests: a guest cannot equip from the backpack");
    if (!g_trace) return;
    g_server_inventory_write = (InventoryWriteFn)kServerInventoryWrite;
    if (((uintptr_t*)kServerInventoryMethods)[0] != kServerInventoryWrite ||
        !replace_method(kServerInventoryMethods, 0, (void*)server_inventory_write_hook))
        log_line("diagnostics: cannot watch the inventories' writes");
}

// --- The journal on a guest's game ---
// The journal shows what two things say, both kept on the client's side and both filled by the
// server's journal in single player, where client and server share the process:
// - each journal entry's state (active, done and so on) is a byte in one table the game keeps for the
//   whole process: entries of 0x18 bytes from [0x142A7CBC0] to [0x142A7CBC8] (+8 the entry's name
//   hash, +0x14 the state bits), found by hash through 101 buckets at [0x142A7CBA0] (0x143F2202B).
//   The table is made from the game's data, the same in every game;
// - which entries their conditions hide: the client journal ([0x142A7CAC0]) keeps them in a tree at
//   +0x3A0 (root +0x3B0, size +0x3B8; node key +0x18 = the entry). An entry with conditions (arrays
//   at +0x10 and +0x18) shows on a client when it is not in the tree (0x143F20096, method of the
//   journal entries' classes, (entry, realm 0 client / 1 server)).
// - which entries their end conditions close: an entry's second list of conditions (+0x50) closes it,
//   and a closed quest counts as finished (0x143F1FD0C) and leaves the world map's list of a region's
//   quests (0x14348ED1D). The server evaluates the list (0x143F201C3, realm 1); a client looks the
//   entry up in a second tree of the client journal, at +0x3D0 (root +0x3E0, size +0x3E8, allocator
//   +0x3F0; node key +0x18 = the entry, compared as a pointer).
// On a guest's game every state stayed empty and no entry was hidden or closed, so its journal and world
// map listed the wrong quests (a quest the host's choices closed stayed open). The host's DLL sends all
// three, whenever they change: u32 count, then u32 hash and u32 state for each entry that has a state;
// u32 count, then the u64 key (journal_entry_key) of each hidden entry; u32 count, then the u32 id of
// each closed entry. The ids come from the game's table of journal entry objects, [0x142A7CB80] to
// [0x142A7CB88] (0x18 bytes: +0 the object, +8 its id; by id through 101 buckets at [0x142A7CB60],
// 0x143F21E83), made from the game's data and the same in every game. The guest's DLL puts the states
// in its table, every other entry empty, answers the entries' "shown on this client" from the hidden
// list, and keeps its client journal's closed tree the same as the host's, with the game's tree insert
// and erase.
const uintptr_t kJournalEntries = 0x142A7CBC0;
const uintptr_t kJournalObjects = 0x142A7CB80;
const uintptr_t kClientJournal = 0x142A7CAC0;
const int kJournalEntrySize = 0x18, kJournalEntryHash = 8, kJournalEntryState = 0x14;
const int kJournalObjectSize = 0x18, kJournalObjectId = 8;
const int kClientJournalHidden = 0x3A0;   // tree anchor; root +0x10, size +0x18
const int kClientJournalClosed = 0x3D0;   // tree anchor; root +0x10, size +0x18, allocator +0x20
const uintptr_t kJournalShown = 0x143F20096;
const uintptr_t kJournalShownEntries[] = {0x142070268, 0x1420702B8, 0x142070308, 0x141E222D8, 0x141ECDA38, 0x141ECDAA8};
typedef bool (*JournalShownFn)(void* entry, int realm);
ULONGLONG g_journal_built = 0;
uint64_t* g_journal_hidden = nullptr;  // guest: sorted keys (journal_entry_key) of the entries the host's conditions hide
uint32_t g_journal_hidden_count = 0;
bool g_journal_hidden_ready = false;
uint32_t* g_journal_closed = nullptr;  // guest: sorted ids of the entries the host's end conditions close
uint32_t g_journal_closed_count = 0;
bool g_journal_closed_ready = false;
ULONGLONG g_journal_closed_checked = 0;

int compare_hash_state(const void* a, const void* b) {
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : x > y;
}

int compare_key64(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}

// The game's EASTL red-black trees: node right +0, left +8, parent and colour +0x10, key from +0x18;
// anchor rightmost +0, leftmost +8, root +0x10 (and colour), size +0x18, allocator +0x20.
const uintptr_t kTreeAllocate = 0x143003BE5;  // (allocator, size, alignment, 0, 0)
const uintptr_t kTreeInsert = 0x142FDC766;    // (node, parent, anchor, side 0 left / 1 right)
const uintptr_t kTreeErase = 0x142FDC341;     // (node, anchor): unlinks the node and rebalances
const uintptr_t kTreeFree = 0x1430040AB;      // (allocator, node, size)

// A tree's nodes in order, at most max of them; returns how many.
uint32_t tree_nodes(char* anchor, char** out, uint32_t max) {
    char* stack[128];
    int depth = 0;
    uint32_t found = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && found < max) {
        if (node && node != anchor) {
            if (depth < 128) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        out[found++] = node;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    return found;
}

// A journal entry object's identity in every game: its title's string id (+0x28) and the first of
// its text entries' hashes (+0x30, an array with its count at -4). The object itself holds no hash.
uint64_t journal_entry_key(const char* entry) {
    uint32_t title = *(const uint32_t*)(entry + 0x28);
    const uint32_t* texts = *(const uint32_t* const*)(entry + 0x30);
    uint32_t first = texts && texts[-1] ? texts[0] : 0;
    return ((uint64_t)title << 32) | first;
}

// Host, from the party HUD's update (the client's thread).
void build_journal() {
    ULONGLONG now = GetTickCount64();
    if (now < g_journal_built + 1000) return;
    g_journal_built = now;
    char* begin = *(char**)kJournalEntries;
    char* end = *(char**)(kJournalEntries + 8);
    char* journal = *(char**)kClientJournal;
    if (!begin || end <= begin || !journal) return;
    uint32_t count = (uint32_t)((end - begin) / kJournalEntrySize), with = 0;
    for (uint32_t i = 0; i < count; i++)
        if (*(uint8_t*)(begin + i * kJournalEntrySize + kJournalEntryState)) with++;
    char* anchor = journal + kClientJournalHidden;
    uint32_t hidden = field<uint32_t>(anchor, 0x18);
    uint32_t closed = field<uint32_t>(journal + kClientJournalClosed, 0x18);
    if (hidden > 100000 || closed > 100000) return;
    uint32_t size = 12 + with * 8 + hidden * 8 + closed * 4;
    char* data = (char*)malloc(size);
    if (!data) return;
    memcpy(data, &with, 4);
    char* at = data + 4;
    for (uint32_t i = 0; i < count; i++) {
        const char* entry = begin + i * kJournalEntrySize;
        uint32_t state = *(const uint8_t*)(entry + kJournalEntryState);
        if (!state) continue;
        memcpy(at, entry + kJournalEntryHash, 4);
        memcpy(at + 4, &state, 4);
        at += 8;
    }
    uint64_t* keys = (uint64_t*)(at + 4);
    uint32_t found = 0;
    char* stack[128];
    int depth = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && found < hidden) {
        if (node && node != anchor) {
            if (depth < 128) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        char* entry = field<char*>(node, 0x18);
        if (entry) keys[found++] = journal_entry_key(entry);
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    memcpy(at, &found, 4);
    qsort(keys, found, 8, compare_key64);
    // The closed entries, by their ids in the table of journal entry objects. The tree holds them in
    // the order of their addresses, which the search below needs.
    at = (char*)(keys + found);
    uint32_t* ids = (uint32_t*)(at + 4);
    uint32_t named = 0;
    char** entries = closed ? (char**)malloc(closed * sizeof(char*)) : nullptr;
    char* objects = *(char**)kJournalObjects;
    char* objects_end = *(char**)(kJournalObjects + 8);
    if (entries && objects && objects_end > objects) {
        uint32_t listed = tree_nodes(journal + kClientJournalClosed, entries, closed);
        for (uint32_t i = 0; i < listed; i++) entries[i] = field<char*>(entries[i], 0x18);
        for (char* row = objects; row + kJournalObjectSize <= objects_end && named < listed; row += kJournalObjectSize) {
            char* object = field<char*>(row, 0);
            if (object && bsearch(&object, entries, listed, sizeof(char*), compare_key64))
                ids[named++] = field<uint32_t>(row, kJournalObjectId);
        }
    }
    free(entries);
    memcpy(at, &named, 4);
    qsort(ids, named, 4, compare_hash_state);
    size = 12 + with * 8 + found * 8 + named * 4;
    EnterCriticalSection(&g_lock);
    bool changed = mirror_offer(g_journal_mirror, data, size);
    uint32_t version = g_journal_mirror.sending.version;
    LeaveCriticalSection(&g_lock);
    if (changed)
        log_line("journal: version %u for the guests (%u of %u entries have a state, %u hidden, %u closed)", version, with, count,
                 found, named);
}

// Guest, from the party HUD's update (the client's thread): makes the client journal's closed tree hold
// the entries that the host's closes and no others, after each version and then once a second, since a
// change of level brings a new client journal.
void sync_closed_entries(bool now) {
    ULONGLONG tick = GetTickCount64();
    if (!g_journal_closed_ready || (!now && tick < g_journal_closed_checked + 1000)) return;
    g_journal_closed_checked = tick;
    char* journal = *(char**)kClientJournal;
    char* objects = *(char**)kJournalObjects;
    char* objects_end = *(char**)(kJournalObjects + 8);
    if (!journal || !objects || objects_end <= objects) return;
    char* anchor = journal + kClientJournalClosed;
    uint32_t size = field<uint32_t>(anchor, 0x18);
    if (size > 100000) return;
    uint64_t* wanted = (uint64_t*)malloc((g_journal_closed_count + 1) * 8);
    char** nodes = (char**)malloc((size + 1) * sizeof(char*));
    if (!wanted || !nodes) {
        free(wanted);
        free(nodes);
        return;
    }
    uint32_t want = 0;
    for (char* row = objects; row + kJournalObjectSize <= objects_end && want < g_journal_closed_count; row += kJournalObjectSize) {
        uint32_t id = field<uint32_t>(row, kJournalObjectId);
        char* object = field<char*>(row, 0);
        if (object && bsearch(&id, g_journal_closed, g_journal_closed_count, 4, compare_hash_state)) wanted[want++] = (uint64_t)object;
    }
    qsort(wanted, want, 8, compare_key64);
    uint32_t listed = tree_nodes(anchor, nodes, size), removed = 0, added = 0;
    for (uint32_t i = 0; i < listed; i++) {
        uint64_t key = field<uint64_t>(nodes[i], 0x18);
        if (bsearch(&key, wanted, want, 8, compare_key64)) continue;
        field<uint32_t>(anchor, 0x18)--;
        ((void (*)(void*, void*))kTreeErase)(nodes[i], anchor);
        ((void (*)(void*, void*, size_t))kTreeFree)(anchor + 0x20, nodes[i], 0x20);
        removed++;
    }
    for (uint32_t i = 0; i < want; i++) {
        char* parent = anchor;
        char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
        bool there = false;
        while (node && node != anchor) {
            uint64_t key = field<uint64_t>(node, 0x18);
            if (key == wanted[i]) {
                there = true;
                break;
            }
            parent = node;
            node = (char*)(field<uintptr_t>(node, wanted[i] < key ? 8 : 0) & ~(uintptr_t)1);
        }
        if (there) continue;
        char* fresh = (char*)((void* (*)(void*, size_t, size_t, int, int))kTreeAllocate)(anchor + 0x20, 0x20, 8, 0, 0);
        if (!fresh) break;
        field<uint64_t>(fresh, 0x18) = wanted[i];
        int side = parent == anchor || wanted[i] < field<uint64_t>(parent, 0x18) ? 0 : 1;
        ((void (*)(void*, void*, void*, int))kTreeInsert)(fresh, parent, anchor, side);
        field<uint32_t>(anchor, 0x18)++;
        added++;
    }
    if (added || removed || now)
        log_line("journal: %u entries closed in your game, as in the host's (%u added, %u removed, %u of the host's not found)",
                 field<uint32_t>(anchor, 0x18), added, removed, g_journal_closed_count - want);
    free(wanted);
    free(nodes);
}

// Guest, from the party HUD's update (the client's thread).
void apply_journal() {
    EnterCriticalSection(&g_lock);
    Backpack pending = g_journal_mirror.pending;
    if (pending.ready) g_journal_mirror.pending = {};
    LeaveCriticalSection(&g_lock);
    if (!pending.ready) return;
    uint64_t with = 0, hidden = 0, closed = 0;
    if (pending.size >= 4) memcpy(&with, pending.data, 4);
    if (pending.size >= 8 + with * 8) memcpy(&hidden, pending.data + 4 + with * 8, 4);
    if (pending.size >= 12 + with * 8 + hidden * 8) memcpy(&closed, pending.data + 8 + with * 8 + hidden * 8, 4);
    char* begin = *(char**)kJournalEntries;
    char* end = *(char**)(kJournalEntries + 8);
    if (pending.size != 12 + with * 8 + hidden * 8 + closed * 4 || !begin || end <= begin) {
        free(pending.data);
        return;
    }
    uint32_t* pairs = (uint32_t*)(pending.data + 4);
    qsort(pairs, with, 8, compare_hash_state);
    uint32_t count = (uint32_t)((end - begin) / kJournalEntrySize), set = 0;
    for (uint32_t i = 0; i < count; i++) {
        char* entry = begin + i * kJournalEntrySize;
        uint32_t key = *(uint32_t*)(entry + kJournalEntryHash);
        const uint32_t* found = (const uint32_t*)bsearch(&key, pairs, with, 8, compare_hash_state);
        *(uint8_t*)(entry + kJournalEntryState) = found ? (uint8_t)found[1] : 0;
        if (found) set++;
    }
    uint64_t* keys = (uint64_t*)malloc(hidden ? hidden * 8 : 8);
    if (keys) {
        memcpy(keys, pending.data + 8 + with * 8, hidden * 8);
        free(g_journal_hidden);
        g_journal_hidden = keys;
        g_journal_hidden_count = (uint32_t)hidden;
        g_journal_hidden_ready = true;
    }
    uint32_t* ids = (uint32_t*)malloc(closed ? closed * 4 : 4);
    if (ids) {
        memcpy(ids, pending.data + 12 + with * 8 + hidden * 8, closed * 4);
        free(g_journal_closed);
        g_journal_closed = ids;
        g_journal_closed_count = (uint32_t)closed;
        g_journal_closed_ready = true;
    }
    log_line("journal: version %u in your game (%u of %u entries have a state, %u hidden, %u closed)", pending.version, set, count,
             (unsigned)hidden, (unsigned)closed);
    free(pending.data);
    sync_closed_entries(true);
}

// Guest: whether a journal entry shows on this client, from the host's hidden list.
bool journal_shown_hook(void* entry, int realm) {
    if (g_host || realm != 0 || !g_journal_hidden_ready || !entry) return ((JournalShownFn)kJournalShown)(entry, realm);
    uint32_t* conditions = field<uint32_t*>(entry, 0x10);
    uint32_t* more = field<uint32_t*>(entry, 0x18);
    if ((!conditions || !conditions[-1]) && (!more || !more[-1])) return true;
    uint64_t key = journal_entry_key((const char*)entry);
    return !bsearch(&key, g_journal_hidden, g_journal_hidden_count, 8, compare_key64);
}

// Diagnostics (ANCHOR_TRACE): for eight seconds after a file anchor-journaltrace appears next to the
// DLL, each distinct (method, entry hash, realm, result) that the journal entries' classes answer
// (JournalEntryBase table 0x142070240 and JournalEntry table 0x1420702E0, methods 2 to 14; at most
// four arguments each), with its caller, so that the host's and a guest's answers can be compared.
struct JournalTraced {
    uintptr_t table;
    int slot;
    uintptr_t original;
};
JournalTraced g_journal_traced[] = {
    {0x142070240, 2, 0}, {0x142070240, 3, 0}, {0x142070240, 4, 0}, {0x142070240, 5, 0}, {0x142070240, 6, 0},
    {0x142070240, 8, 0}, {0x1420702E0, 2, 0}, {0x1420702E0, 3, 0}, {0x1420702E0, 4, 0}, {0x1420702E0, 5, 0},
    {0x1420702E0, 6, 0}, {0x1420702E0, 8, 0}, {0x1420702E0, 9, 0}, {0x1420702E0, 10, 0}, {0x1420702E0, 11, 0},
    {0x1420702E0, 12, 0}, {0x1420702E0, 13, 0}, {0x1420702E0, 14, 0},
};
ULONGLONG g_journal_trace_until = 0, g_journal_trace_checked = 0;
uint64_t g_journal_trace_seen[4096];
int g_journal_trace_seen_count = 0;
typedef uintptr_t (*JournalMethodFn)(void*, uintptr_t, uintptr_t, uintptr_t);

void note_journal_call(int index, void* entry, uintptr_t realm, uintptr_t result, void* back) {
    if (!g_journal_trace_until || GetTickCount64() > g_journal_trace_until || !entry) return;
    uint64_t entry_key = journal_entry_key((const char*)entry);
    uint32_t hash = (uint32_t)(entry_key >> 32) ^ (uint32_t)entry_key * 2654435761u;
    uint64_t key = ((uint64_t)hash << 32) | ((uint64_t)index << 16) | ((realm & 0xFF) << 8) | (result & 0xFF);
    for (int i = 0; i < g_journal_trace_seen_count; i++)
        if (g_journal_trace_seen[i] == key) return;
    if (g_journal_trace_seen_count < 4096) g_journal_trace_seen[g_journal_trace_seen_count++] = key;
    const JournalTraced& traced = g_journal_traced[index];
    log_line("journal call: %s slot %d entry %016llx realm %d -> %d (from %p)", traced.table == 0x1420702E0 ? "JournalEntry" : "JournalEntryBase",
             traced.slot, (unsigned long long)entry_key, (int)realm, (int)(result & 0xFF), back);
}

template <int I>
uintptr_t journal_trace_hook(void* self, uintptr_t a, uintptr_t b, uintptr_t c) {
    uintptr_t result = ((JournalMethodFn)g_journal_traced[I].original)(self, a, b, c);
    note_journal_call(I, self, a, result, __builtin_return_address(0));
    return result;
}

template <int... I>
void install_journal_trace(std::integer_sequence<int, I...>) {
    void* hooks[] = {(void*)journal_trace_hook<I>...};
    for (int i = 0; i < (int)sizeof...(I); i++) {
        JournalTraced& traced = g_journal_traced[i];
        traced.original = ((uintptr_t*)traced.table)[traced.slot];
        if (!replace_method(traced.table, traced.slot, hooks[i])) traced.original = 0;
    }
}

void check_journal_trace() {
    ULONGLONG now = GetTickCount64();
    if (!g_trace || now < g_journal_trace_checked + 500) return;
    g_journal_trace_checked = now;
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-journaltrace", path);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(path);
    g_journal_trace_seen_count = 0;
    g_journal_trace_until = now + 8000;
    log_line("diagnostics: the journal entries' answers traced for eight seconds");
}

// Diagnostics (ANCHOR_TRACE): the first 40 events that the map's sub-area entities get, with the
// stack (see "The local map's sub-area name").
const uintptr_t kMapProxyMethods = 0x141E5B4D0;
EntityEventFn g_map_proxy_event = nullptr;
int g_map_proxy_events = 0;

uintptr_t map_proxy_event_hook(void* self, void* event) {
    if (g_map_proxy_events < 40) {
        g_map_proxy_events++;
        log_line("map sub-area entity %p gets event %08x; stack:", self, field<uint32_t>(event, 8));
        log_stack();
    }
    return g_map_proxy_event(self, event);
}

void watch_journal(bool host) {
    if (g_trace) g_map_proxy_event = (EntityEventFn)replace_method(kMapProxyMethods, 5, (void*)map_proxy_event_hook);
    if (!host) {
        int hooked = 0;
        for (uintptr_t entry : kJournalShownEntries)
            if (*(uintptr_t*)entry == kJournalShown && replace_method(entry, 0, (void*)journal_shown_hook)) hooked++;
        if (hooked != (int)(sizeof kJournalShownEntries / sizeof *kJournalShownEntries))
            log_line("only %d of the journal entries' kinds can be told what the host's journal hides", hooked);
    }
    if (g_trace) install_journal_trace(std::make_integer_sequence<int, sizeof g_journal_traced / sizeof *g_journal_traced>());
}

// --- The map's pins on a guest's game ---
// A map pin's methods (5 classes, tables from 0x141EA6390) answer for the client (realm 0) from the
// pin's state that the client's map manager keeps: managers by realm at [0x14295E280 + realm * 8]; the
// client's has a map from pin id (pin +0x18) to a u32 of state bits at +0x300 (EASTL: anchor +0x308,
// root +0x318, size +0x320, allocator +0x328; node: right +0, left +8, parent and colour +0x10, key
// +0x18, value +0x1C; lookup 0x143483335), and +0x330 says it is ready. A pin without a state counts
// as shown and enabled. In single player the states come from the side that shares the process with
// the server, so on a guest's game the map was empty and its map showed every pin, also the ones not
// found yet. The host's DLL sends its client's states (u32 count, then u32 pin id and u32 state each;
// then the mini map's two bytes and the u32 sub-area name, both below) whenever they change, and the guest's DLL puts each into its own map with the game's allocator
// (0x143003BE5) and tree insert (0x142FDC766), or updates the one it has.
const uintptr_t kMapManagers = 0x14295E280;
const int kPinStates = 0x300, kPinStatesAnchor = 0x308, kPinStatesSize = 0x320, kPinStatesAllocator = 0x328, kMapReady = 0x330;
ULONGLONG g_pins_built = 0;
bool g_pins_changed = false;  // guest: a new version of the pins went in (see announce_journal_and_map)
char g_radar_shown[2] = {1, 1};  // guest: the host's mini map's +0x110 and +0x111

// The HUD's mini map (UIRadarComp, table 0x141E93B30) registers callbacks with the client's map
// manager (+0x370: tree, anchor +0x378, root +0x388; node +0x18 the object, +0x20 the function) that
// mark it for a rebuild (+0x220, +0x221); the rebuild (0x143533180) draws pins only while +0x111 is set,
// which the host's game sets with its level (the mini map's on/off; +0x110 the same for the map). The
// host sends both bytes with the pins, and the guest's mini map gets them and a rebuild after each
// version.
const uintptr_t kRadarMethods = 0x141E93B30;
const int kMapCallbacks = 0x370, kRadarShown = 0x110, kRadarDirty = 0x220;

// The local map's sub-area name ("Gracevine" under "The Emerald Graves"): the string id at
// UIMapCompData +0x5DC. The map's sub-area entities (ClientBWMapProxyEntity, table 0x141E5B4D0; event
// handler slot 5) write their RegionStringID there on event D44B5578 and clear it on D9AC3E63. Both
// come from the server as player events (NetworkLogicFirePlayerEventMessage 5E4A62AC, client listener
// 0x143A68857: +0x40 event indexes, +0x48 the player's id, +0x50 the entity), and the server's sub-area
// triggers fire them for the host's player only, never for a guest's (checked 2026-12-08: the guest's
// client gets other player events for its own player, none of these). So a guest's map showed no
// name. The host sends its id with the pins, and the guest's DLL writes it: the party's sub-area, as the
// game counts the party where its leader is. The UI's component data by type: 0x143A172E0(), then its
// method at +0x1A8 (type, 1).
const uintptr_t kUiComponents = 0x143A172E0, kUIMapCompDataType = 0x142D92CA0;
const int kMapSubArea = 0x5DC;
uint32_t g_sub_area = 0;  // guest: the host's sub-area name
bool g_sub_area_known = false;
ULONGLONG g_sub_area_checked = 0;

char* ui_map_data() {
    void* components = ((void* (*)())kUiComponents)();
    if (!components) return nullptr;
    return ((char* (*)(void*, uintptr_t, bool))(*(uintptr_t**)components)[0x1A8 / 8])(components, kUIMapCompDataType, true);
}

char* find_radar(char* manager) {
    char* anchor = manager + kMapCallbacks + 8;
    char* stack[64];
    int depth = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while (node || depth) {
        if (node && node != anchor) {
            if (depth < 64) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        char* object = field<char*>(node, 0x18);
        if (object && *(uintptr_t*)object == kRadarMethods) return object;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    return nullptr;
}

// Host, from the party HUD's update (the client's thread).
void build_pins() {
    ULONGLONG now = GetTickCount64();
    if (now < g_pins_built + 1000) return;
    g_pins_built = now;
    char* manager = *(char**)kMapManagers;
    if (!manager) return;
    char* anchor = manager + kPinStatesAnchor;
    uint32_t count = field<uint32_t>(manager, kPinStatesSize);
    if (count > 200000) return;
    char* data = (char*)malloc(4 + count * 8 + 6);
    if (!data) return;
    uint32_t* pairs = (uint32_t*)(data + 4);
    uint32_t found = 0;
    char* stack[128];
    int depth = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && found < count) {
        if (node && node != anchor) {
            if (depth < 128) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        pairs[found * 2] = field<uint32_t>(node, 0x18);
        pairs[found * 2 + 1] = field<uint32_t>(node, 0x1C);
        found++;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    memcpy(data, &found, 4);
    char* radar = find_radar(manager);
    data[4 + found * 8] = radar ? field<char>(radar, kRadarShown) : 1;
    data[4 + found * 8 + 1] = radar ? field<char>(radar, kRadarShown + 1) : 1;
    char* map_data = ui_map_data();
    uint32_t sub_area = map_data ? field<uint32_t>(map_data, kMapSubArea) : 0;
    memcpy(data + 4 + found * 8 + 2, &sub_area, 4);
    EnterCriticalSection(&g_lock);
    bool changed = mirror_offer(g_pins_mirror, data, 4 + found * 8 + 6);
    uint32_t version = g_pins_mirror.sending.version;
    LeaveCriticalSection(&g_lock);
    if (changed) log_line("map pins: version %u for the guests (%u pin states)", version, found);
}

// Guest: one pin's state into the client's map, as the game's own insert does it.
bool put_pin_state(char* manager, uint32_t id, uint32_t state) {
    char* anchor = manager + kPinStatesAnchor;
    char* parent = anchor;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while (node && node != anchor) {
        int32_t key = field<int32_t>(node, 0x18);
        if (key == (int32_t)id) {
            field<uint32_t>(node, 0x1C) = state;
            return true;
        }
        parent = node;
        node = (char*)(field<uintptr_t>(node, (int32_t)id < key ? 8 : 0) & ~(uintptr_t)1);
    }
    char* fresh = (char*)((void* (*)(void*, size_t, size_t, int, int))kTreeAllocate)(manager + kPinStatesAllocator, 0x20, 4, 0, 0);
    if (!fresh) return false;
    field<uint32_t>(fresh, 0x18) = id;
    field<uint32_t>(fresh, 0x1C) = state;
    int side = parent == anchor || (int32_t)id < field<int32_t>(parent, 0x18) ? 0 : 1;
    ((void (*)(void*, void*, void*, int))kTreeInsert)(fresh, parent, anchor, side);
    field<uint32_t>(manager, kPinStatesSize)++;
    return true;
}

// Guest, from the party HUD's update (the client's thread).
void apply_pins() {
    EnterCriticalSection(&g_lock);
    Backpack pending = g_pins_mirror.pending;
    if (pending.ready) g_pins_mirror.pending = {};
    LeaveCriticalSection(&g_lock);
    if (!pending.ready) return;
    char* manager = *(char**)kMapManagers;
    uint32_t count = 0;
    if (pending.size >= 4) memcpy(&count, pending.data, 4);
    if (!manager || pending.size != 4 + count * 8 + 6) {
        free(pending.data);
        return;
    }
    const uint32_t* pairs = (const uint32_t*)(pending.data + 4);
    uint32_t put = 0;
    for (uint32_t i = 0; i < count; i++)
        if (put_pin_state(manager, pairs[i * 2], pairs[i * 2 + 1])) put++;
    field<uint8_t>(manager, kMapReady) = 1;
    g_pins_changed = true;
    g_radar_shown[0] = pending.data[4 + count * 8];
    g_radar_shown[1] = pending.data[4 + count * 8 + 1];
    memcpy(&g_sub_area, pending.data + 4 + count * 8 + 2, 4);
    g_sub_area_known = true;
    log_line("map pins: version %u in your game (%u of %u pin states; your map now has %u)", pending.version, put, count,
             field<uint32_t>(manager, kPinStatesSize));
    free(pending.data);
}

// --- The map's dynamic pins on a guest's game ---
// Pins that the level's logic shows and hides at run time (quest objectives, a "!" for a quest to
// take) are records of 0x40 bytes that the client's map manager keeps per map: a tree at +0x38 (anchor
// +0x38, root +0x48; node key +0x18 = the map's GUID, +0x28/+0x30 the records' begin and end).
// Record: +0 its asset, +8 its GUID, +0x20 position, +0x2C ?, +0x30 floor, +0x34 flags (bit 0 shown,
// bit 4 gone, bit 5 floor to work out, bits 7-8 the realm). The map screen's list (0x1434895E9) takes
// the shown ones. Every game has the same records; the host's level turns them on and off, so on a
// guest's game none was shown. The host's DLL sends its client's records (u32 map count; per map its
// GUID and u32 record count; per record its GUID and its bytes +0x20..+0x37) whenever they change, and
// the guest's DLL copies them onto its records with the same GUIDs (keeping its own realm bits).
const int kDynamicPinMaps = 0x38, kDynamicPinRecord = 0x40, kDynamicPinTail = 0x20, kDynamicPinTailSize = 0x18;
const uint32_t kDynamicPinRealmBits = 0x180;
ULONGLONG g_dynamic_pins_built = 0;
uint32_t g_dynamic_pins_logged = 0;  // host: what the log last told (see build_dynamic_pins)

// The map nodes of a client map manager's dynamic pins, in a fixed order (in-order walk).
int dynamic_pin_maps(char* manager, char** maps, int capacity) {
    char* anchor = manager + kDynamicPinMaps;
    char* stack[64];
    int depth = 0, count = 0;
    char* node = (char*)(field<uintptr_t>(anchor, 0x10) & ~(uintptr_t)1);
    while ((node || depth) && count < capacity) {
        if (node && node != anchor) {
            if (depth < 64) stack[depth++] = node;
            node = (char*)(field<uintptr_t>(node, 8) & ~(uintptr_t)1);
            continue;
        }
        node = stack[--depth];
        maps[count++] = node;
        node = (char*)(field<uintptr_t>(node, 0) & ~(uintptr_t)1);
    }
    return count;
}

// Host, from the party HUD's update (the client's thread).
void build_dynamic_pins() {
    ULONGLONG now = GetTickCount64();
    if (now < g_dynamic_pins_built + 1000) return;
    g_dynamic_pins_built = now;
    char* manager = *(char**)kMapManagers;
    if (!manager) return;
    char* maps[256];
    int count = dynamic_pin_maps(manager, maps, 256);
    uint32_t size = 4, records = 0;
    for (int i = 0; i < count; i++) {
        char* begin = field<char*>(maps[i], 0x28);
        char* end = field<char*>(maps[i], 0x30);
        uint32_t n = begin && end > begin ? (uint32_t)((end - begin) / kDynamicPinRecord) : 0;
        size += 20 + n * (16 + kDynamicPinTailSize);
        records += n;
    }
    char* data = (char*)malloc(size);
    if (!data) return;
    char* at = data;
    memcpy(at, &count, 4);
    at += 4;
    for (int i = 0; i < count; i++) {
        char* begin = field<char*>(maps[i], 0x28);
        char* end = field<char*>(maps[i], 0x30);
        uint32_t n = begin && end > begin ? (uint32_t)((end - begin) / kDynamicPinRecord) : 0;
        memcpy(at, maps[i] + 0x18, 16);
        memcpy(at + 16, &n, 4);
        at += 20;
        for (uint32_t k = 0; k < n; k++) {
            char* record = begin + k * kDynamicPinRecord;
            memcpy(at, record + 8, 16);
            memcpy(at + 16, record + kDynamicPinTail, kDynamicPinTailSize);
            at += 16 + kDynamicPinTailSize;
        }
    }
    // A pin that follows something that moves changes its position every frame: the log tells only
    // when the shown ones change.
    uint32_t shown = 0, signature = 2166136261u;
    for (const char* look = data + 4; look < at;) {
        uint32_t n;
        memcpy(&n, look + 16, 4);
        look += 20;
        for (uint32_t k = 0; k < n; k++, look += 16 + kDynamicPinTailSize) {
            uint32_t flags;
            memcpy(&flags, look + 16 + 0x14, 4);
            if (!(flags & 1)) continue;
            shown++;
            for (int b = 0; b < 16; b++) signature = (signature ^ (uint8_t)look[b]) * 16777619u;
        }
    }
    EnterCriticalSection(&g_lock);
    bool changed = mirror_offer(g_dynamic_pins_mirror, data, size);
    uint32_t version = g_dynamic_pins_mirror.sending.version;
    LeaveCriticalSection(&g_lock);
    if (changed && signature != g_dynamic_pins_logged) {
        g_dynamic_pins_logged = signature;
        log_line("map dynamic pins: version %u for the guests (%d maps, %u records, %u shown)", version, count, records, shown);
    }
}

// Guest, from the party HUD's update (the client's thread).
void apply_dynamic_pins() {
    EnterCriticalSection(&g_lock);
    Backpack pending = g_dynamic_pins_mirror.pending;
    if (pending.ready) g_dynamic_pins_mirror.pending = {};
    LeaveCriticalSection(&g_lock);
    if (!pending.ready) return;
    char* manager = *(char**)kMapManagers;
    char* maps[256];
    int local = manager ? dynamic_pin_maps(manager, maps, 256) : 0;
    const char* at = pending.data;
    const char* end = pending.data + pending.size;
    uint32_t count = 0, copied = 0, missing = 0, shown = 0, flags_changed = 0;
    if (pending.size >= 4) memcpy(&count, at, 4);
    at += 4;
    for (uint32_t i = 0; i < count && at + 20 <= end; i++) {
        const char* guid = at;
        uint32_t n;
        memcpy(&n, at + 16, 4);
        at += 20;
        if (at + (size_t)n * (16 + kDynamicPinTailSize) > end) break;
        char* map = nullptr;
        for (int k = 0; k < local && !map; k++)
            if (memcmp(maps[k] + 0x18, guid, 16) == 0) map = maps[k];
        char* begin = map ? field<char*>(map, 0x28) : nullptr;
        char* stop = map ? field<char*>(map, 0x30) : nullptr;
        for (uint32_t r = 0; r < n; r++, at += 16 + kDynamicPinTailSize) {
            char* record = nullptr;
            for (char* look = begin; look && look + kDynamicPinRecord <= stop && !record; look += kDynamicPinRecord)
                if (memcmp(look + 8, at, 16) == 0) record = look;
            if (!record) {
                missing++;
                continue;
            }
            uint32_t before = field<uint32_t>(record, 0x34);
            uint32_t own = before & kDynamicPinRealmBits;
            memcpy(record + kDynamicPinTail, at + 16, kDynamicPinTailSize);
            field<uint32_t>(record, 0x34) = (field<uint32_t>(record, 0x34) & ~kDynamicPinRealmBits) | own;
            if ((before ^ field<uint32_t>(record, 0x34)) & 0x7F) flags_changed++;
            copied++;
            if (field<uint32_t>(record, 0x34) & 1) shown++;
        }
    }
    // Only a change of what shows makes the map and the mini map take the pins again (a moving pin's
    // position alone does not), and only that is logged.
    if (flags_changed) {
        g_pins_changed = true;
        log_line("map dynamic pins: version %u in your game (%u records copied, %u shown, %u not found)", pending.version, copied,
                 shown, missing);
    }
    free(pending.data);
}

// The HUD's quest tracker and mini map, and the map screen, are made by UI components that hear the
// client journal's and the client map manager's "created" messages (UI handler 0x14352F692:
// JournalSystemEntityCreatedMessage C79D5BD1 registers callbacks with the client journal, +0x340 and
// +0x370; BWMapManagerCreatedMessage B92952B4 sets the map up; BWMapMultiplayerMapPinsUpdatedMessage
// FB7C4310 marks the pins for an update). A guest's game posts the first two when its level loads,
// before the guest's DLL starts its HUD, so its tracker stayed empty and its mini map showed no pins.
// Once the HUD shows and the host's journal and pins came, the guest's DLL posts them again, once per
// client journal and map manager, as the game does (0x143F25267 and 0x1434846DD), and the third after
// each new version of the pins.
const uintptr_t kPostJournalCreated = 0x143F25267;  // posts JournalSystemEntityCreatedMessage
const uintptr_t kMapCreatedMessage = 0x144B2B474, kPinsUpdatedMessage = 0x144B2B4A3;  // make them
const uintptr_t kLocalMessageRelease = 0x1438BBD35;
// The client journal's message handler (method 0 of its table, this = the journal): on
// JournalServerSetActiveQuestMessage (5B428A62; +0x40 quests to add, +0x48 to take out, u32 hashes
// with the count at -4) it updates its active quests and then tells its callbacks (+0x370) in any
// case: with both lists empty it only tells them.
const uintptr_t kClientJournalHandler = 0x143F2595F;
const uint32_t kJournalCategory = 0xD9F3ECA4, kSetActiveQuest = 0x5B428A62;
void* g_journal_announced = nullptr;
void* g_map_announced = nullptr;
uint32_t g_journal_told = 0;  // the last journal version the HUD was told about
const int kClientJournalLoaded = 0x410;  // client journal: set once its data is in (the HUD's quest tracker waits for it)
bool g_radar_dirty = true;
extern Mirror g_journal_mirror;

void tell_journal_callbacks(void* journal) {
    static uint32_t empty[2] = {0, 0};
    alignas(16) uint8_t message[0x60] = {};
    field<uint32_t>(message, 8) = kJournalCategory;
    field<uint32_t>(message, 0xC) = kSetActiveQuest;
    field<uint32_t*>(message, 0x40) = &empty[1];
    field<uint32_t*>(message, 0x48) = &empty[1];
    ((void (*)(void*, void*))kClientJournalHandler)(journal, message);
}

void post_local(uintptr_t make) {
    char* globals = *(char**)kClientGlobals;
    if (!globals) return;
    alignas(16) uint8_t message[0x60] = {};
    ((void (*)(void*))make)(message);
    ((void (*)(void*, void*))kPostMessage)(globals + 8, message);
    ((void (*)(void*))kLocalMessageRelease)(message);
}

// Guest, from the party HUD's update (the client's thread).
ULONGLONG g_hud_seen_at = 0;

void* g_level_journal = nullptr;  // the client journal of the level being played, and since when
ULONGLONG g_level_journal_at = 0;

void announce_journal_and_map() {
    void* journal = *(void**)kClientJournal;
    ULONGLONG now = GetTickCount64();
    if (journal != g_level_journal) {  // a new level (also after a region change): its HUD comes later
        g_level_journal = journal;
        g_level_journal_at = now;
    }
    if (!g_hud_visible || !g_hud_seen) return;
    if (!g_hud_seen_at) g_hud_seen_at = now;
    // The HUD's components are made a moment after its graph starts.
    if (now < g_hud_seen_at + 3000 || now < g_level_journal_at + 3000) return;
    if (journal && journal != g_journal_announced && g_journal_hidden_ready) {
        g_journal_announced = journal;
        g_journal_told = 0;
        ((void (*)())kPostJournalCreated)();
        log_line("journal: your HUD's quest tracker is told the journal is here");
    }
    if (journal && journal == g_journal_announced && g_journal_mirror.have != g_journal_told) {
        g_journal_told = g_journal_mirror.have;
        field<uint8_t>(journal, kClientJournalLoaded) = 1;  // the quest tracker waits for it
        tell_journal_callbacks(journal);
    }
    void* map = *(void**)kMapManagers;
    if (map && map != g_map_announced && field<uint8_t>(map, kMapReady)) {
        g_map_announced = map;
        g_pins_changed = false;
        post_local(kMapCreatedMessage);
        post_local(kPinsUpdatedMessage);
        g_radar_dirty = true;
        log_line("map pins: your mini map and map are told the map manager is here");
    } else if (map && g_pins_changed) {
        g_pins_changed = false;
        post_local(kPinsUpdatedMessage);
        g_radar_dirty = true;
    }
    char* radar = map ? find_radar((char*)map) : nullptr;
    if (radar && (g_radar_dirty || field<char>(radar, kRadarShown) != g_radar_shown[0] || field<char>(radar, kRadarShown + 1) != g_radar_shown[1])) {
        g_radar_dirty = false;
        field<char>(radar, kRadarShown) = g_radar_shown[0];
        field<char>(radar, kRadarShown + 1) = g_radar_shown[1];
        field<uint8_t>(radar, kRadarDirty) = 1;
        field<uint8_t>(radar, kRadarDirty + 1) = 1;
    }
    if (g_sub_area_known && now >= g_sub_area_checked + 500) {
        g_sub_area_checked = now;
        char* map_data = ui_map_data();
        if (map_data && field<uint32_t>(map_data, kMapSubArea) != g_sub_area) {
            field<uint32_t>(map_data, kMapSubArea) = g_sub_area;
            log_line("map: your local map's sub-area name is now the host's (%08x)", g_sub_area);
        }
    }
}

// --- The map screen (see "A map's fog of war on a guest's game") ---
// Host: the server map manager's listener (entry 0x141E44B70, handler 0x14336BDC0), kept for the fog
// tree. Guest: the map screen's listener (entry 0x141E73D90, handler 0x1434847CF) holds the server's
// fog answer (AFC1E115) until the host's DLL sent the bytes, then gets it with the guest's own copy;
// after 8 s without them it gets the answer without fog.
const uintptr_t kServerMapListenerEntry = 0x141E44B70, kServerMapListener = 0x14336BDC0;
const uintptr_t kClientMapListenerEntry = 0x141E73D90, kClientMapListener = 0x1434847CF;
const uint32_t kFogDataSent = 0xAFC1E115;
const ULONGLONG kFogPatience = 8000;
PaperdollListenerFn g_server_map_listener = nullptr, g_client_map_listener = nullptr;

uintptr_t server_map_listener_hook(void* self, void* message) {
    g_map_listener = self;
    return g_server_map_listener(self, message);
}

uintptr_t client_map_listener_hook(void* self, void* message) {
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

// Diagnostics (ANCHOR_TRACE, host): the paperdoll scene's other entity (table 0x141E45F30, entry 5 =
// 0x143367E7C) starts a record manager on "Start" (0x14336CE03: entity at +0x148, shown = none, entries
// rebuilt from the party, the party leader shown, which sends PaperdollPreCharacterChangedMessage) and
// stops it on "Stop". Logged with the call chain, to see where a second Start comes from.
const uintptr_t kPaperdollStarterMethods = 0x141E45F30, kPaperdollStarter = 0x143367E7C;
PaperdollEventFn g_paperdoll_starter = nullptr;

uintptr_t paperdoll_starter_hook(void* entity, void* event) {
    uint32_t id = field<uint32_t>(event, 8);
    log_line("paperdoll scene entity %p gets event %08x", entity, id);
    CONTEXT here = {};
    RtlCaptureContext(&here);
    log_unwound(&here);
    return g_paperdoll_starter(entity, event);
}

void watch_paperdolls(bool host) {
    if (host) {
        g_event_sync_listener = (PaperdollListenerFn)kEventSyncListener;
        if (((uintptr_t*)kEventSyncListenerMethods)[0] != kEventSyncListener ||
            !replace_method(kEventSyncListenerMethods, 0, (void*)event_sync_listener_hook))
            log_line("cannot watch the event syncs: with a guest, some of the campaign's events fire twice");
    }
    if (host && g_trace) {
        g_paperdoll_starter = (PaperdollEventFn)kPaperdollStarter;
        if (((uintptr_t*)kPaperdollStarterMethods)[5] != kPaperdollStarter ||
            !replace_method(kPaperdollStarterMethods, 5, (void*)paperdoll_starter_hook))
            log_line("diagnostics: cannot watch the paperdoll scene's start");
        g_paperdoll_event = (PaperdollEventFn)kPaperdollEvent;
        if (((uintptr_t*)kPaperdollEventMethods)[5] != kPaperdollEvent || !replace_method(kPaperdollEventMethods, 5, (void*)paperdoll_event_hook))
            log_line("diagnostics: cannot watch the paperdoll entity's events");
    }
    GetEnvironmentVariableA("ANCHOR_SPAWN_FLAGS", g_spawn_flags, sizeof g_spawn_flags);
    if (g_trace || g_spawn_flags[0]) {
        void* hooks[2] = {(void*)make_server_hook<0>, (void*)make_server_hook<1>};
        for (int i = 0; i < 2; i++) {
            g_make_servers[i] = (MakeServerFn)kMakeServers[i];
            if (*(uintptr_t*)kMakeServerEntries[i] != kMakeServers[i] || !replace_method(kMakeServerEntries[i], 0, hooks[i]))
                log_line("diagnostics: cannot watch how the server is made (%d)", i);
        }
    }
    {
        char traffic[8] = "";
        if (GetEnvironmentVariableA("ANCHOR_TRAFFIC", traffic, sizeof traffic) && traffic[0] == '1') watch_traffic();
    }
    if (!host) watch_plot_flags();
    if (g_trace) {
        g_client_sublevel = (SubLevelListenerFn)kClientSubLevel;
        if (*(uintptr_t*)kClientSubLevelEntry != kClientSubLevel || !replace_method(kClientSubLevelEntry, 0, (void*)client_sublevel_hook))
            log_line("diagnostics: cannot watch the client's sub-levels");
        if (host) {
            g_server_sublevel = (SubLevelListenerFn)kServerSubLevel;
            if (*(uintptr_t*)kServerSubLevelEntry != kServerSubLevel || !replace_method(kServerSubLevelEntry, 0, (void*)server_sublevel_hook))
                log_line("diagnostics: cannot watch the server's sub-levels");
        }
    }
    if (host) {
        g_blueprint_state_write = (BlueprintStateWriteFn)kBlueprintStateWrite;
        for (uintptr_t entry : kBlueprintStateWriteEntries)
            if (*(uintptr_t*)entry != kBlueprintStateWrite || !replace_method(entry, 0, (void*)blueprint_state_write_hook))
                log_line("cannot guard the blueprint entities' network state (%llx): a guest's Inventory may crash the host",
                         (unsigned long long)entry);
    }
    if (host && g_trace) {
        g_brain_listener = (BrainListenerFn)kBrainListener;
        if (*(uintptr_t*)kBrainListenerEntry != kBrainListener || !replace_method(kBrainListenerEntry, 0, (void*)brain_listener_hook))
            log_line("diagnostics: cannot watch the character edits");
    }
    void* hooks[4] = {(void*)paperdoll_listener_hook<0>, (void*)paperdoll_listener_hook<1>, (void*)client_paperdoll_hook,
                      (void*)paperdoll_listener_hook<3>};
    for (int i = 0; i < 4; i++) {
        bool wanted = i < 2 ? host : i == 2 ? true : g_trace;
        if (!wanted) continue;
        g_paperdoll_listeners[i] = (PaperdollListenerFn)kPaperdollListeners[i];
        if (*(uintptr_t*)kPaperdollListenerEntries[i] != kPaperdollListeners[i] ||
            !replace_method(kPaperdollListenerEntries[i], 0, hooks[i]))
            log_line("cannot watch the %s: a guest's Character Record or Inventory may not work", kPaperdollListenerNames[i]);
    }
    for (int i = 0; host && i < 4; i++)
        if (((uintptr_t*)kPaperdollAnswerTables[i])[2] != kToClients ||
            !replace_method(kPaperdollAnswerTables[i], 2, (void*)paperdoll_answer_thunk))
            log_line("cannot steer the paperdoll answers (table %llx): the other players' screens will follow each one's",
                     (unsigned long long)kPaperdollAnswerTables[i]);
}

// Each client puts the guests' faces on the characters of the slots that wear guests' characters (the
// party portraits are in slot order), once for each character made.
void* g_dressed[kBodies];
bool g_no_face_logged = false;

// Diagnostics: a file anchor-redress next to the DLL puts the faces on again.
ULONGLONG g_redress_checked = 0;

void check_redress() {
    ULONGLONG now = GetTickCount64();
    if (now < g_redress_checked + 1000) return;
    g_redress_checked = now;
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-redress", path);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    CloseHandle(file);
    DeleteFileW(path);
    memset(g_dressed, 0, sizeof g_dressed);
    log_line("diagnostics: the faces are put on again");
}

// Diagnostics (ANCHOR_TRACE): for six seconds after a file anchor-uitrace appears next to the DLL,
// each distinct (property hash, caller) of the UI system's property methods (+0xA8 get, +0xD8 set).
typedef uintptr_t (*UiPropertyFn)(void*, uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
const uintptr_t kUiMainMethods = 0x141EA7E70;
UiPropertyFn g_ui_get = nullptr, g_ui_set = nullptr;
ULONGLONG g_ui_trace_until = 0, g_ui_trace_checked = 0;
uint64_t g_ui_traced[1024];
int g_ui_traced_count = 0;

void note_ui_property(const char* what, uint32_t hash, void* back, uintptr_t value) {
    if (!g_ui_trace_until || GetTickCount64() > g_ui_trace_until) return;
    uint64_t key = ((uint64_t)hash << 32) ^ (uint64_t)(uintptr_t)back ^ (what[0] == 's' ? 1 : 0);
    for (int i = 0; i < g_ui_traced_count; i++)
        if (g_ui_traced[i] == key) return;
    if (g_ui_traced_count < 1024) g_ui_traced[g_ui_traced_count++] = key;
    log_line("ui property %s %08x from %p (value %llx)", what, hash, back, (unsigned long long)value);
}

uintptr_t ui_get_hook(void* ui, uint32_t hash, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    note_ui_property("get", hash, __builtin_return_address(0), a4);
    return g_ui_get(ui, hash, a3, a4, a5, a6, a7);
}

uintptr_t ui_set_hook(void* ui, uint32_t hash, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    note_ui_property("set", hash, __builtin_return_address(0), a3);
    return g_ui_set(ui, hash, a3, a4, a5, a6, a7);
}

void check_ui_trace() {
    ULONGLONG now = GetTickCount64();
    if (!g_trace || now < g_ui_trace_checked + 500) return;
    g_ui_trace_checked = now;
    wchar_t path[MAX_PATH];
    beside_dll(L"anchor-uitrace", path);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(path);
    if (!g_ui_get) {
        g_ui_get = (UiPropertyFn)((uintptr_t*)kUiMainMethods)[0xA8 / 8];
        g_ui_set = (UiPropertyFn)((uintptr_t*)kUiMainMethods)[0xD8 / 8];
        replace_method(kUiMainMethods, 0xA8 / 8, (void*)ui_get_hook);
        replace_method(kUiMainMethods, 0xD8 / 8, (void*)ui_set_hook);
    }
    g_ui_traced_count = 0;
    g_ui_trace_until = now + 6000;
    log_line("diagnostics: UI properties traced for six seconds");
}

void dress_portraits(Vector* members) {
    check_ui_trace();
    check_journal_trace();
    check_redress();
    Wears wears = {};
    if (g_host) {
        for (int i = 0; i < kBodies; i++) {
            if (!g_bodies[i].worn || !g_bodies[i].wanted) continue;
            WornFace& face = wears.faces[wears.count++];
            face.index = i;
            face.head_id = g_bodies[i].head_id;
            memcpy(face.character, g_bodies[i].character.more + 1, sizeof face.character);
        }
    } else {
        EnterCriticalSection(&g_lock);
        wears = g_worn;
        LeaveCriticalSection(&g_lock);
    }
    for (uint32_t i = 0; i < wears.count; i++) {
        int index = wears.faces[i].index;
        if (index < 0 || index >= kBodies || members->end - members->begin < (index + 1) * 8) continue;
        void** reference = *(void***)(members->begin + index * 8);
        char* creature = reference && *reference ? (char*)*reference - 8 : nullptr;
        if (!creature || creature == g_dressed[index]) continue;
        g_dressed[index] = creature;
        const Blob* face = nullptr;
        if (g_host) {
            face = g_bodies[index].own ? &g_bodies[index].own->face : nullptr;
        } else if (g_have_mine && memcmp(wears.faces[i].character, g_mine.more + 1, sizeof wears.faces[i].character) == 0) {
            face = &g_my_face;
        }
        if (!face) {
            if (!g_no_face_logged) log_line("party slot %d wears another guest's character, whose face this game does not have", index);
            g_no_face_logged = true;
            continue;
        }
        if (!wear_face(creature, *face, wears.faces[i].head_id)) log_line("party slot %d: the guest's face could not be put on", index);
    }
}

// Host: the paperdolls of guests' characters. A client paperdoll manager (one per screen) keeps the
// creature it shows (+0xD8, weak reference) and that creature's party member (+0xE4). On the host the
// server makes the paperdoll of a slot that wears a guest's character from the guest's Inquisitor
// blueprint (see blueprint_query_hook); its client creature gets the guest's face here, and the header
// and the item names take it for the guest's character (see world_creature_of). The members of the
// slots that wear guests' characters are copied from the server's thread (g_body_members).
bool is_creature(char* entity);
const int kPaperdollShown = 0xD8, kPaperdollShownMember = 0xE4;
volatile int g_body_members[kBodies] = {-1, -1, -1, -1};
char* g_client_paperdolls[8];
int g_client_paperdoll_count = 0;
void* g_dressed_paperdolls[8];
int g_dressed_paperdoll_count = 0;

void note_client_paperdoll(char* manager) {
    for (int i = 0; i < g_client_paperdoll_count; i++)
        if (g_client_paperdolls[i] == manager) return;
    if (g_client_paperdoll_count < 8) g_client_paperdolls[g_client_paperdoll_count++] = manager;
}

// Server thread, after the party's update.
void note_body_members() {
    char* manager = (char*)((void* (*)())kPartyManager)();
    for (int i = 0; i < kBodies; i++) {
        char* slot = manager && g_bodies[i].wanted && g_bodies[i].worn ? (char*)((void* (*)(void*, int))kSlotByIndex)(manager, i) : nullptr;
        g_body_members[i] = slot ? field<int>(slot, kSlotId) : -1;
    }
}

char* paperdoll_shown(char* manager) {
    void** reference = field<void**>(manager, kPaperdollShown);
    return reference && *reference ? (char*)*reference - 8 : nullptr;
}

// The slot whose guest's character a shown paperdoll stands for, or -1.
int paperdoll_body(char* creature) {
    for (int i = 0; g_host && creature && i < g_client_paperdoll_count; i++) {
        if (paperdoll_shown(g_client_paperdolls[i]) != creature) continue;
        int member = field<int>(g_client_paperdolls[i], kPaperdollShownMember);
        for (int k = 0; member >= 0 && k < kBodies; k++)
            if (g_body_members[k] == member) return k;
    }
    return -1;
}

// From the party HUD's update (the client's thread), on the host.
void dress_paperdolls() {
    if (g_hud_visible) {  // no screen open: the next paperdolls are new creatures
        g_dressed_paperdoll_count = 0;
        return;
    }
    for (int i = 0; i < g_client_paperdoll_count; i++) {
        char* shown = paperdoll_shown(g_client_paperdolls[i]);
        int index = is_creature(shown) ? paperdoll_body(shown) : -1;
        if (index < 0 || !g_bodies[index].own) continue;
        bool dressed = false;
        for (int k = 0; k < g_dressed_paperdoll_count && !dressed; k++) dressed = g_dressed_paperdolls[k] == shown;
        if (dressed) continue;
        if (!wear_face(shown, g_bodies[index].own->face, g_bodies[index].head_id)) continue;
        g_dressed_paperdolls[g_dressed_paperdoll_count < 8 ? g_dressed_paperdoll_count++ : 0] = shown;
        log_line("the paperdoll %p shows %s's character (slot %d)", shown, g_bodies[index].character.name, index);
    }
}

// --- The Character Record and Inventory header for a guest's character ---
// The header (name, "Level n Class" and the class icon) of the creature these screens show is made by
// 0x1435DF248(name component, creature, mode), called from the name component's listener (entry
// 0x141EB5718, this = component + 0xD0): for PaperdollCharacterChangedMessage (DD09A8E8) with the shown
// creature at +0x38 and mode 1 when the selection (+0x28) is 0; for 4D0DAA5D with the local player's
// character and mode 2. Mode 1 names the creature after the character-creation holder (+0x20, the host's
// save character); otherwise the name is the creature's own name string. The class label comes from
// the UIPartyMemberData row of the creature's party member id (component data +0x48 → asset +0x18: rows
// of 0x50, member id +0, LevelClass string +8), or for member 0 from the creature's class (data +0x148,
// ClassName +0x18 / ClassNameFemale +0x1C by the holder's gender); the level comes from the member's
// world creature (client party 0x14341EFB4). On a slot a guest's character wears, the screens show the
// companion's paperdoll ("Varric, Level 1 Rogue"). For a creature that stands for a guest's character,
// the DLL makes the header itself with mode 1 while the holder carries the guest's name and gender, the
// member's row the guest's class name, and the shown creature's data the guest's class (for the icon).
typedef uintptr_t (*ListenerFn)(void* self, void* message);
const uintptr_t kNameListenerEntry = 0x141EB5718, kNameListener = 0x1435BF58C;
const uintptr_t kRecordHeader = 0x1435DF248;      // (name component, creature, mode)
const uintptr_t kClientPartyMember = 0x14341EFB4; // (client party, member id): the member's creature
const uintptr_t kLocalPlayerSource = 0x1439B99D8, kLocalPlayerCharacter = 0x1439B6E1C;  // as the listener finds it
const uintptr_t kClientGame = 0x1429C2A50;
const uint32_t kPaperdollCharacterChanged = 0xDD09A8E8, kLocalCharacterChanged = 0x4D0DAA5D;
ListenerFn g_name_listener = nullptr;
char g_header_name[64];
bool g_header_logged = false;

char* client_holder() {
    void* party = ((void* (*)(int))kRealmParty)(0);
    return party ? ((char* (*)(void*))(*(void***)party)[1])(party) : nullptr;
}

// The guest's character that a party member's world creature wears on this client, if this game knows it.
bool guest_character_of(char* world, CustomCharacter* out) {
    for (int i = 0; world && i < kBodies; i++) {
        if (g_dressed[i] != world) continue;
        if (g_host) {
            if (!g_bodies[i].worn) return false;
            *out = g_bodies[i].character;
            return true;
        }
        EnterCriticalSection(&g_lock);
        Wears wears = g_worn;
        LeaveCriticalSection(&g_lock);
        for (uint32_t k = 0; k < wears.count; k++)
            if (wears.faces[k].index == i && g_have_mine &&
                memcmp(wears.faces[k].character, g_mine.more + 1, sizeof wears.faces[k].character) == 0) {
                *out = g_mine;
                return true;
            }
        return false;
    }
    return false;
}

// A creature entity, by its type's class id (the range the game itself checks, 0x142D164D8..DA).
bool is_creature(char* entity) {
    if (!entity) return false;
    char* type = ((char* (*)(void*))(*(void***)entity)[0])(entity);
    uint16_t id = type ? field<uint16_t>(type, 0x28) : 0, low = *(uint16_t*)0x142D164D8, high = *(uint16_t*)0x142D164DA;
    return type && (uint16_t)(id - low) <= (uint16_t)(high - low);
}

// The world creature a shown creature (a paperdoll, or the world creature itself) stands for.
char* world_creature_of(char* shown) {
    char* data = shown ? field<char*>(shown, 0x30) : nullptr;
    if (!data) return nullptr;
    int body = paperdoll_body(shown);  // a guest's character's paperdoll, from an Inquisitor blueprint
    if (body >= 0 && g_dressed[body]) return (char*)g_dressed[body];
    int member = field<int>(data, 0x140);
    if (member == 0) return shown;
    void* party = ((void* (*)())kPartyHudOwner)();
    return party ? ((char* (*)(void*, int))kClientPartyMember)(party, member) : nullptr;
}

char* my_world_creature(int* member);

void show_guest_header(char* component, char* shown, char* world, const CustomCharacter& guest) {
    char* holder = client_holder();
    char* shown_data = field<char*>(shown, 0x30);
    char* world_data = field<char*>(world, 0x30);
    char* guest_class = world_data ? field<char*>(world_data, 0x148) : nullptr;  // CreatureClass
    if (!holder || !shown_data) {
        ((void (*)(void*, void*, int))kRecordHeader)(component, shown, 1);
        return;
    }
    int gender = (int)guest.values[3];
    int member = field<int>(shown_data, 0x140);
    int saved_member = member;
    // On the guest's own screen the shown creature is its world creature, whose data names member 0:
    // the level would be the host's Inquisitor's. It is named after the guest's party member meanwhile.
    int mine = -1;
    if (!g_host && member == 0 && my_world_creature(&mine) == world && mine > 0) member = mine;
    // The host's paperdoll of a guest's character is made from an Inquisitor blueprint too.
    int body = paperdoll_body(shown);
    if (body >= 0 && g_body_members[body] > 0) member = g_body_members[body];
    int* row_label = nullptr;
    char* data = field<char*>(component, 0x10);
    char* asset = data ? field<char*>(data, 0x48) : nullptr;
    char* rows = asset ? field<char*>(asset, 0x18) : nullptr;
    uint32_t count = rows ? *(uint32_t*)(rows - 4) : 0;
    for (uint32_t i = 0; member && guest_class && i < count && !row_label; i++)
        if (field<int>(rows + 0x50 * i, 0) == member) row_label = (int*)(rows + 0x50 * i + 8);
    snprintf(g_header_name, sizeof g_header_name, "%s", guest.name);
    const char* saved_name = field<const char*>(holder, kHolderName);
    int saved_gender = field<int>(holder, kHolderGender);
    char* saved_class = field<char*>(shown_data, 0x148);
    int saved_label = row_label ? *row_label : 0;
    field<const char*>(holder, kHolderName) = g_header_name;
    field<int>(holder, kHolderGender) = gender;
    if (row_label) *row_label = field<int>(guest_class, gender == 1 ? 0x1C : 0x18);
    if (guest_class && shown_data != world_data) field<char*>(shown_data, 0x148) = guest_class;
    field<int>(shown_data, 0x140) = member;
    ((void (*)(void*, void*, int))kRecordHeader)(component, shown, 1);
    field<int>(shown_data, 0x140) = saved_member;
    field<char*>(shown_data, 0x148) = saved_class;
    if (row_label) *row_label = saved_label;
    field<int>(holder, kHolderGender) = saved_gender;
    field<const char*>(holder, kHolderName) = saved_name;
    if (!g_header_logged) {
        g_header_logged = true;
        log_line("the Character Record/Inventory header shows a guest's character: %s (shown %p, world %p, member %d%s)", guest.name,
                 shown, world, member, row_label ? ", class label of the guest's class" : "");
    }
}

uintptr_t name_listener_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    char* shown = nullptr;
    int mode = 1;
    if (type == kPaperdollCharacterChanged) {
        shown = field<char*>(message, 0x38);
    } else if (type == kLocalCharacterChanged) {
        char* game = *(char**)kClientGame;
        void* source = game && field<void*>(game, 0x60) ? ((void* (*)(void*))kLocalPlayerSource)(field<void*>(game, 0x60)) : nullptr;
        shown = source ? ((char* (*)(void*))kLocalPlayerCharacter)(source) : nullptr;
        mode = 2;
    }
    CustomCharacter guest;
    char* world = is_creature(shown) ? world_creature_of(shown) : nullptr;
    if (!world || !guest_character_of(world, &guest)) return g_name_listener(self, message);
    (void)mode;
    show_guest_header((char*)self - 0xD0, shown, world, guest);
    return 0;
}

// --- "Equipped by" for a guest's character ---
// Item lists, item cards and stores name the character an item is on with 0x1435B2D81(creature,
// string out). For a creature whose data names party member 0, it copies the character-creation
// holder's name (+0x20, the host's save character); for any other creature, it uses the creature's
// own name text (virtual +0x3E0). A guest's body is made from an Inquisitor blueprint (member 0), so
// on every client its items read "Equipped by <the host's character>". The routine gets the holder
// from the client party's method 1 (table 0x141E63B60; it returns +0x328), and that method is hooked
// through holder_of_thunk, which also passes the caller's rbx and return address. When the caller is
// the name routine (its rbx is then the creature) and the creature stands for a guest's character,
// the hook returns a stand-in holder that carries the guest's name; the routine reads nothing else
// from it.
const uintptr_t kClientPartyObjectMethods = 0x141E63B60, kClientHolderOf = 0x14341E838;
const uintptr_t kCharacterNameBack = 0x1435B2E00;  // in 0x1435B2D81, right after it asks for the holder
typedef char* (*HolderOfFn)(void* party);
HolderOfFn g_holder_of = nullptr;
char g_named_holder[0x30];
char g_named_name[64];
int g_named_logged = 0;

extern "C" char* holder_of_hook(void* party, char* creature, void* back) {
    char* holder = g_holder_of(party);
    if (back != (void*)kCharacterNameBack || !holder || !is_creature(creature)) return holder;
    CustomCharacter guest;
    char* world = world_creature_of(creature);
    bool found = world && guest_character_of(world, &guest);
    if (g_trace && g_named_logged < 12) {
        g_named_logged++;
        log_line("item owner's name: creature %p (world %p): %s", creature, world, found ? guest.name : "the save's character");
    }
    if (!found) return holder;
    snprintf(g_named_name, sizeof g_named_name, "%s", guest.name);
    field<const char*>(g_named_holder, kHolderName) = g_named_name;
    return g_named_holder;
}
asm(".globl holder_of_thunk\n"
    "holder_of_thunk:\n"
    "    mov %rbx, %rdx\n"
    "    mov (%rsp), %r8\n"
    "    jmp holder_of_hook\n");
extern "C" void holder_of_thunk();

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
void* g_observed[8];
int g_observed_count = 0;

void observe_remote_members(Vector* members, void* local) {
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
RequestScreenFn g_request_screen = nullptr;
char* g_screen_asked = nullptr;  // the manager whose screen waits for its answer
ULONGLONG g_screen_answer_at = 0;
int g_screen_rows[2];  // {count, member id}: the answer's member list (count at -4)

// The guest's game does not even ask: the request (and what the original does on the client with it)
// held up the host's own screen whenever it opened while a guest's screen was open.
uintptr_t request_screen_hook(void* manager) {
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
WaitRenderJobFn g_wait_render_job = nullptr;
char* volatile g_framed = nullptr;  // the guest's world creature while one of its screens is open
volatile bool g_framed_hidden = false;
ULONGLONG g_framed_since = 0;

// Diagnostics (ANCHOR_TRACE): a file anchor-view next to the DLL holding "x y z bx by bz" puts the
// camera of the guest's screens at x y z, looking against the (horizontal) back vector, instead of in
// front of its character. Read every second; without the file the normal framing is back.
float g_view_override[6];
volatile bool g_view_override_on = false;
ULONGLONG g_view_checked = 0;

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

void wait_render_job_hook(void* self) {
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
int g_framed_type = 0;
float g_dim_before = 0, g_dim_set = -1;

void dim_world() {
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

void party_hud_update_hook(void* self, float seconds) {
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
    dress_portraits(members);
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

// --- Setup ---

bool right_game() {
    HMODULE exe = GetModuleHandleW(nullptr);
    if ((uintptr_t)exe != kImageBase) return false;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)exe;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)((const uint8_t*)exe + dos->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kImageTimestamp || nt->OptionalHeader.SizeOfImage != kImageSize) return false;
    void** socket = (void**)kMemorySocketMethods;
    void** client = (void**)kClientNetMethods;
    return (uintptr_t)socket[kDestroySlot] == kMemorySocketDestroy && (uintptr_t)socket[kSendSlot] == kMemorySocketSend &&
           (uintptr_t)socket[kReceiveSlot] == kMemorySocketReceive && (uintptr_t)client[kSetupSlot] == kClientNetSetup &&
           (uintptr_t)client[kLostSlot] == kClientNetLost;
}

// Replace one entry of a method table. Returns the previous entry, or null when the table cannot be written.
void* replace_method(uintptr_t table, int slot, void* replacement) {
    void** entry = (void**)table + slot;
    DWORD old;
    if (!VirtualProtect(entry, sizeof *entry, PAGE_READWRITE, &old)) return nullptr;
    void* previous = *entry;
    *entry = replacement;
    VirtualProtect(entry, sizeof *entry, old, &old);
    return previous;
}

// The log is written next to the DLL. Host and guest get their own file, so that two copies of the
// game that run from one folder do not write over each other.
HMODULE g_self = nullptr;  // this DLL

void open_log(HMODULE self, bool host) {
    wchar_t path[MAX_PATH];
    DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    while (length && path[length - 1] != L'\\' && path[length - 1] != L'/') length--;
    if (length + 24 > MAX_PATH) return;
    wcscpy(path + length, host ? L"anchor-host.log" : L"anchor-join.log");
    g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
}

void setup(HMODULE self) {
    char mode[64] = "";
    GetEnvironmentVariableA("ANCHOR", mode, sizeof mode);
    if (!mode[0]) return;
    g_self = self;
    InitializeCriticalSection(&g_lock);
    bool host = strncmp(mode, "host", 4) == 0 && (mode[4] == 0 || mode[4] == ':');
    open_log(self, host);
    char trace[16] = "";
    if (GetEnvironmentVariableA("ANCHOR_TRACE", trace, sizeof trace)) g_trace = atoi(trace);
    {
        char screens[8] = "";
        g_paperdoll_native = GetEnvironmentVariableA("ANCHOR_PAPERDOLL_NATIVE", screens, sizeof screens) && screens[0] == '1';
        char encoding[16] = "";
        g_compact_encoding = GetEnvironmentVariableA("ANCHOR_ENCODING", encoding, sizeof encoding) && strcmp(encoding, "compact") == 0;
        g_guest_screens_off = !g_paperdoll_native &&
                              GetEnvironmentVariableA("ANCHOR_GUEST_SCREENS", screens, sizeof screens) && screens[0] == '0';
        g_screen_answer_off = GetEnvironmentVariableA("ANCHOR_SCREEN_ANSWER", screens, sizeof screens) && screens[0] == '0';
    }

    if (!host && strncmp(mode, "join:", 5) == 0 && strlen(mode + 5) < sizeof g_join_address) strcpy(g_join_address, mode + 5);
    if (!host && strcmp(mode, "join") != 0 && !g_join_address[0]) {
        log_line("unknown ANCHOR mode '%s': doing nothing", mode);
        return;
    }
    if (host && mode[4] == ':') g_port = atoi(mode + 5);
    if (g_port < 1 || g_port > 65535) {
        log_line("bad port in ANCHOR='%s': doing nothing", mode);
        return;
    }
    if (!right_game()) {
        log_line("this is not the game build the mod was made for (patch 11, build 922724): doing nothing");
        return;
    }
    // The originals are stored before the table entries change, so a hook never runs without one.
    g_destroy = (DestroyFn)kMemorySocketDestroy;
    g_send = (SendFn)kMemorySocketSend;
    g_receive = (ReceiveFn)kMemorySocketReceive;
    g_setup = (SetupFn)kClientNetSetup;
    g_lost = (LostFn)kClientNetLost;
    g_host = host;
    if (!replace_method(kMemorySocketMethods, kDestroySlot, (void*)destroy_hook) ||
        !replace_method(kMemorySocketMethods, kSendSlot, (void*)send_hook) ||
        !replace_method(kMemorySocketMethods, kReceiveSlot, (void*)receive_hook) ||
        !replace_method(kClientNetMethods, kSetupSlot, (void*)setup_hook) ||
        !replace_method(kClientNetMethods, kLostSlot, (void*)lost_hook)) {
        log_line("cannot change a method table: %lu", GetLastError());
        return;
    }
    if (g_trace) {
        if ((uintptr_t)((void**)kStreamSetMethods)[kReadSlot] != kStreamSetRead ||
            !replace_method(kStreamSetMethods, kReadSlot, (void*)read_set_hook))
            log_line("cannot watch the reading of packets");
        g_watch_ghost_reads = (uintptr_t)((void**)kGhostManagerMethods)[1] == kGhostManagerRead;
        g_fate = (FateFn)kGhostManagerFate;
        if ((uintptr_t)((void**)kGhostManagerMethods)[kGhostFateSlot] != kGhostManagerFate ||
            !replace_method(kGhostManagerMethods, kGhostFateSlot, (void*)fate_hook))
            log_line("cannot watch the fate of ghost packets");
        g_write_ghosts = (WriteGhostsFn)kGhostManagerWrite;
        if ((uintptr_t)((void**)kGhostManagerMethods)[kGhostWriteSlot] != kGhostManagerWrite ||
            !replace_method(kGhostManagerMethods, kGhostWriteSlot, (void*)write_ghosts_hook))
            log_line("cannot watch the writing of ghosts");
        g_client_party_handler = (ClientPartyHandlerFn)kClientPartyHandler;
        if ((uintptr_t)((void**)kClientPartyMethods)[0] != kClientPartyHandler ||
            !replace_method(kClientPartyMethods, 0, (void*)client_party_handler_hook))
            log_line("cannot watch the client's party messages");

        g_create_ghost = (CreateGhostFn)kGhostFactoryCreate;
        if ((uintptr_t)((void**)kGhostFactoryMethods)[0] != kGhostFactoryCreate ||
            !replace_method(kGhostFactoryMethods, 0, (void*)create_ghost_hook))
            log_line("cannot watch the making of ghosts");
    }
    AddVectoredExceptionHandler(1, fault_logger);
    if (g_trace) watch_conversations();
    if (host) {
        g_creature_teleport = (CreatureTeleportFn)kCreatureTeleport;
        g_distance_event = (EntityEventFn2)kDistanceEvent;
        g_teleport_entity_event = (EntityEventFn2)kTeleportEntityEvent;
        if ((uintptr_t)((void**)kServerCreatureMethods)[kCreatureTeleportSlot] != kCreatureTeleport ||
            (uintptr_t)((void**)kDistanceEventMethods)[5] != kDistanceEvent ||
            (uintptr_t)((void**)kTeleportEntityMethods)[5] != kTeleportEntityEvent ||
            !replace_method(kServerCreatureMethods, kCreatureTeleportSlot, (void*)creature_teleport_hook) ||
            !replace_method(kDistanceEventMethods, 5, (void*)distance_event_hook) ||
            !replace_method(kTeleportEntityMethods, 5, (void*)teleport_entity_event_hook))
            log_line("cannot watch the teleports: a guest that strays from the host is pulled back");
    }
    g_client_conversation = (MessageHandlerFn)kClientConversationHandler;
    g_server_conversation = (MessageHandlerFn)kServerConversationHandler;
    if (*(uintptr_t*)kClientConversationEntry != kClientConversationHandler ||
        *(uintptr_t*)kServerConversationEntry != kServerConversationHandler ||
        !replace_method(kClientConversationEntry, 0, (void*)client_conversation_hook) ||
        !replace_method(kServerConversationEntry, 0, (void*)server_conversation_hook))
        log_line("cannot watch the conversations: every player will be put in each one");
    {
        g_ui_state_changed = (UiStateChangedFn)kUiStateChanged;
        if ((uintptr_t)((void**)kUiStateListenerMethods)[5] != kUiStateChanged ||
            !replace_method(kUiStateListenerMethods, 5, (void*)ui_state_changed_hook))
            log_line("cannot watch the UI state: a guest will not get its input back");
        g_ui_handler = (ClientPartyHandlerFn)kUiSystemHandler;
        if ((uintptr_t)((void**)kUiSystemMethods)[0] != kUiSystemHandler ||
            !replace_method(kUiSystemMethods, 0, (void*)ui_handler_hook))
            log_line("cannot watch the UI system's messages%s", g_join_address[0] ? ": cannot join from the main menu" : "");
        g_ui_graph_init = (EntityFn)kUiGraphInit;
        g_ui_graph_deinit = (EntityFn)kUiGraphDeinit;
        g_ui_graph_event = (EntityEventFn)kUiGraphEvent;
        void** graph_methods = (void**)kUiGraphMethods;
        if ((uintptr_t)graph_methods[kUiGraphInitSlot] != kUiGraphInit ||
            (uintptr_t)graph_methods[kUiGraphDeinitSlot] != kUiGraphDeinit ||
            (uintptr_t)graph_methods[kUiGraphEventSlot] != kUiGraphEvent ||
            !replace_method(kUiGraphMethods, kUiGraphInitSlot, (void*)ui_graph_init_hook) ||
            !replace_method(kUiGraphMethods, kUiGraphDeinitSlot, (void*)ui_graph_deinit_hook) ||
            !replace_method(kUiGraphMethods, kUiGraphEventSlot, (void*)ui_graph_event_hook)) {
            g_ui_graph_event = nullptr;
            log_line("cannot watch the UI graphs: a guest will get no HUD");
        }
    }
    g_party_hud_update = (PartyHudUpdateFn)kPartyHudUpdate;
    if ((uintptr_t)((void**)kPartyHudMethods)[kPartyHudUpdateSlot] != kPartyHudUpdate ||
        !replace_method(kPartyHudMethods, kPartyHudUpdateSlot, (void*)party_hud_update_hook))
        log_line("cannot mark the portraits of members other players drive");
    watch_paperdolls(host);
    watch_saves(host);
    watch_inventories(host);
    watch_maps(host);
    watch_journal(host);
    if (!host) {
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
    g_name_listener = (ListenerFn)kNameListener;
    if (*(uintptr_t*)kNameListenerEntry != kNameListener || !replace_method(kNameListenerEntry, 0, (void*)name_listener_hook))
        log_line("cannot watch the Character Record's header: a guest's character shows the companion's name there");
    g_holder_of = (HolderOfFn)kClientHolderOf;
    if (((uintptr_t*)kClientPartyObjectMethods)[1] != kClientHolderOf ||
        !replace_method(kClientPartyObjectMethods, 1, (void*)holder_of_thunk))
        log_line("cannot watch the item owners' names: a guest's character's items name the host's character");
    g_collect_equip_looks = (CollectLooksFn)kEquipItemLooks;
    g_collect_upgrade_looks = (CollectLooksFn)kUpgradeItemLooks;
    if (*(uintptr_t*)kEquipItemLooksEntry != kEquipItemLooks || *(uintptr_t*)kUpgradeItemLooksEntry != kUpgradeItemLooks ||
        !replace_method(kEquipItemLooksEntry, 0, (void*)collect_equip_looks_hook) ||
        !replace_method(kUpgradeItemLooksEntry, 0, (void*)collect_upgrade_looks_hook))
        log_line("cannot watch which armor looks items pick: a guest's character may wear armor made for the host's");
    g_creator_holder = (ClientPartyHandlerFn)kCreatorHolderHandler;
    if ((uintptr_t)((void**)kCreatorHolderMethods)[0] != kCreatorHolderHandler ||
        !replace_method(kCreatorHolderMethods, 0, (void*)creator_holder_hook))
        log_line("cannot watch the character creator's data: guests will see the host's character without a body");
    g_party_update = (PartyUpdateFn)kPartyUpdate;
    if ((uintptr_t)((void**)kPartyUpdateMethods)[kPartyUpdateSlot] != kPartyUpdate ||
        !replace_method(kPartyUpdateMethods, kPartyUpdateSlot, (void*)party_update_hook))
        log_line(host ? "cannot watch the party: guests will not get a companion" : "cannot watch the party: a new character gets no build");
    if (!host) {
        char probe[8] = "";
        g_build_probe = GetEnvironmentVariableA("ANCHOR_BUILD_PROBE", probe, sizeof probe) && probe[0] == '1';
    }
    if (host) {
        g_driven_by_write = (DrivenByWriteFn)kDrivenByWrite;
        if ((uintptr_t)((void**)kDrivenByMethods)[kDrivenBySlot] != kDrivenByWrite ||
            !replace_method(kDrivenByMethods, kDrivenBySlot, (void*)driven_by_write_hook))
            log_line("cannot guard the characters' driver bit: a client joining after a switch can crash the host");
        char body_build[32] = "";
        GetEnvironmentVariableA("ANCHOR_BODY_BUILD", body_build, sizeof body_build);
        g_body_takes_companion_build = strcmp(body_build, "companion") == 0;
        g_body_build_from_file = strcmp(body_build, "file") == 0;
        g_spawner_event = (EntityEventFn2)kSpawnerEvent;
        if ((uintptr_t)((void**)kSpawnerMethods)[kSpawnerEventSlot] != kSpawnerEvent ||
            !replace_method(kSpawnerMethods, kSpawnerEventSlot, (void*)spawner_event_hook))
            log_line("cannot watch the party spawners");
        g_blueprint_query_event = (EntityEventFn2)kBlueprintQueryEvent;
        uintptr_t* spawner_methods = (uintptr_t*)kPaperdollSpawnerMethods;
        if (spawner_methods[kEntityInitSlot] != kEntityInit || spawner_methods[kEntityDeinitSlot] != kEntityDeinit ||
            ((uintptr_t*)kBlueprintQueryMethods)[5] != kBlueprintQueryEvent ||
            !replace_method(kPaperdollSpawnerMethods, kEntityInitSlot, (void*)paperdoll_spawner_init_hook) ||
            !replace_method(kPaperdollSpawnerMethods, kEntityDeinitSlot, (void*)paperdoll_spawner_deinit_hook) ||
            !replace_method(kBlueprintQueryMethods, 5, (void*)blueprint_query_hook))
            log_line("cannot watch the paperdolls' blueprint queries: your screens show a guest's character in the companion's body");
        char respawn[8] = "";
        g_respawn_companions = GetEnvironmentVariableA("ANCHOR_RESPAWN_COMPANIONS", respawn, sizeof respawn) && respawn[0] == '1';
        g_respawn_host = GetEnvironmentVariableA("ANCHOR_RESPAWN_HOST", respawn, sizeof respawn) && respawn[0] == '1';
        g_dump_build = GetEnvironmentVariableA("ANCHOR_DUMP_BUILD", respawn, sizeof respawn) && respawn[0] == '1';
        {
            void* hooks[2] = {(void*)stop_server_hook<0>, (void*)stop_server_hook<1>};
            for (int i = 0; i < 2; i++) {
                g_stop_servers[i] = (StopServerFn)kStopServers[i];
                if (*(uintptr_t*)kStopServerEntries[i] != kStopServers[i] || !replace_method(kStopServerEntries[i], 0, hooks[i]))
                    log_line("cannot watch the server's stop method %d: a guest may follow too early when the host changes regions", i);
            }
        }

        g_time_listener = (PartyHandlerFn)kTimeListener;
        if (*(uintptr_t*)kTimeListenerEntry != kTimeListener || !replace_method(kTimeListenerEntry, 0, (void*)time_listener_hook))
            log_line("cannot watch the time manager: a menu opened by any player will pause everyone");
        g_party_handler = (PartyHandlerFn)kPartyHandler;
        if ((uintptr_t)((void**)kPartyHandlerMethods)[0] != kPartyHandler ||
            !replace_method(kPartyHandlerMethods, 0, (void*)party_handler_hook))
            log_line("cannot watch the party's messages: a guest that leaves takes its companion with it");
    }
    if (host)
        log_line("host mode: the campaign server will also answer on UDP port %d", g_port);
    else
        log_line(g_join_address[0] ? "join mode: will connect to %s once the player passes the title screen"
                                   : "join mode: a server address given with -Client.ServerIp is reached over UDP",
                 g_join_address);
}

}  // namespace

// --- dinput8.dll stand-in: the game only needs DirectInput8Create ---

extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(HINSTANCE instance, DWORD version, REFIID iid, void** out,
                                                                   void* outer) {
    typedef HRESULT(WINAPI * Create)(HINSTANCE, DWORD, REFIID, void**, void*);
    static Create real = nullptr;
    if (!real) {
        wchar_t path[MAX_PATH];
        UINT length = GetSystemDirectoryW(path, MAX_PATH);
        if (length && length + 16 < MAX_PATH) {
            wcscpy(path + length, L"\\dinput8.dll");
            HMODULE module = LoadLibraryW(path);
            if (module) real = (Create)(void*)GetProcAddress(module, "DirectInput8Create");
        }
        if (!real) {
            log_line("the system dinput8.dll could not be loaded: %lu", GetLastError());
            return E_FAIL;
        }
    }
    return real(instance, version, iid, out, outer);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        setup(self);
    }
    return TRUE;
}
