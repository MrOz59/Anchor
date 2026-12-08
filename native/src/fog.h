// A map's fog of war on a guest's game, and the map screen's answer.

#pragma once

#include "core.h"

namespace anchor {

void send_fog(SOCKET udp, const sockaddr_in& to, uint32_t map, uint32_t request, uint32_t first);
void receive_fog(const char* data, int size);
void ask_fog(SOCKET udp, const sockaddr_in& host);
void deliver_fog();
void watch_maps(bool host);

}  // namespace anchor
