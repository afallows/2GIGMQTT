#pragma once

#include "../WiFi.h"

constexpr int SOL_SOCKET = 0;
constexpr int SO_KEEPALIVE = 0;
constexpr int MSG_DONTWAIT = 0;

inline int send(int, const void* data, size_t size, int) {
    hostSocket.output.append(static_cast<const char*>(data), size);
    return static_cast<int>(size);
}
