// The players' datagrams, sealed with the key from ANCHOR_KEY (format in seal.h).

#pragma once

#include "core.h"

namespace anchor {

const int kNothingToRead = -1;  // receive_opened: nothing came (or the socket failed)
const int kRefused = -2;        // receive_opened: a datagram came that does not open, came already, or is too big

// Setup: the key from ANCHOR_KEY and this game's sender id. False, after saying why in the log,
// when there is no key: the DLL then does nothing.
bool install_seal();

// Like sendto: seals and sends `size` bytes. Returns `size`, or SOCKET_ERROR.
int send_sealed(SOCKET udp, const void* data, int size, const sockaddr_in& to);

// Like recvfrom, for one datagram: its plain size in `buffer`, kNothingToRead or kRefused.
int receive_opened(SOCKET udp, char* buffer, int capacity, sockaddr_in& from);

}  // namespace anchor
