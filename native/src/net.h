// UDP twins of the engine's memory sockets: the campaign's server reachable over the network, and a
// guest's client connected to it.

#pragma once

#include "core.h"

namespace anchor {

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
const int kDefaultPort = 25200;  // NetworkSettings.ServerPort

struct Text {
    const char* begin;
    const char* end;
};

typedef void (*LostFn)(void* self, int reason, const Text* text);

struct Twin {
    int port;
    SOCKET udp;
    unsigned sent, received;  // datagrams
    unsigned reported_sent, reported_received;
    // Since the last report: the largest datagram sent (sealed), and how many did not fit in one
    // Ethernet frame (more than 1472 bytes of UDP payload): those travel as IP fragments.
    unsigned largest, fragmented;
};

const int kOneFrame = 1472;  // UDP payload that fits a 1500-byte Ethernet frame

extern bool g_joined;
extern int g_port;
extern bool g_winsock;
extern Twin g_twins[16];
extern int g_twin_count;
extern int g_bad_reads;
SOCKET find_twin(int port);
ULONGLONG silent_for(const sockaddr_in& who);
bool install_sockets();

}  // namespace anchor
