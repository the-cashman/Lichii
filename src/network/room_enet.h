// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include "enet/enet.h"

namespace Network {

constexpr std::size_t RoomChannelCount = 1;
constexpr enet_uint32 RoomUdpMtu = 1200;

inline ENetHost* CreateRoomHost(const ENetAddress* address, std::size_t peer_count) {
    auto* host = enet_host_create(address, peer_count, RoomChannelCount, 0, 0);
    if (host) {
        host->mtu = RoomUdpMtu;
    }
    return host;
}

} // namespace Network
