// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "network/room_enet.h"

namespace {

constexpr std::size_t MaxTunnelUdpPayload = 1252;

int ENET_CALLBACK DropOversizedDatagram(ENetHost* host, ENetEvent*) {
    return host->receivedDataLength > MaxTunnelUdpPayload ? 1 : 0;
}

struct ENetCleanup {
    ~ENetCleanup() {
        enet_deinitialize();
    }
};

} // namespace

TEST_CASE("Room gameplay data crosses a 1280-byte IPv4 path that drops oversized UDP",
          "[network][room]") {
    const bool updated_server = GENERATE(false, true);
    CAPTURE(updated_server);
    REQUIRE(enet_initialize() == 0);
    const ENetCleanup cleanup;

    const auto create_host = [](const ENetAddress* address, bool updated) {
        auto* host = updated ? Network::CreateRoomHost(address, 1)
                             : enet_host_create(address, 1, Network::RoomChannelCount, 0, 0);
        return std::unique_ptr<ENetHost, decltype(&enet_host_destroy)>{host, enet_host_destroy};
    };
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    const auto server = create_host(&address, updated_server);
    const auto client = create_host(nullptr, !updated_server);
    REQUIRE(server);
    REQUIRE(client);
    server->intercept = DropOversizedDatagram;

    auto* peer = enet_host_connect(client.get(), &server->address, Network::RoomChannelCount, 0);
    REQUIRE(peer);

    std::vector<std::size_t> received_sizes;
    const auto pump_until = [&](auto done) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            for (auto* host : {client.get(), server.get()}) {
                ENetEvent event{};
                const int result = enet_host_service(host, &event, 1);
                REQUIRE(result >= 0);
                if (result > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
                    received_sizes.push_back(event.packet->dataLength);
                    enet_packet_destroy(event.packet);
                }
            }
        }
    };
    const auto connected = [&] {
        return server->connectedPeers == 1 && client->connectedPeers == 1;
    };
    pump_until(connected);
    REQUIRE(connected());

    const auto send = [&](std::size_t bytes) {
        const std::array<enet_uint8, 1600> payload{};
        auto* packet = enet_packet_create(payload.data(), bytes, ENET_PACKET_FLAG_RELIABLE);
        REQUIRE(packet);
        if (enet_peer_send(peer, 0, packet) != 0) {
            enet_packet_destroy(packet);
            FAIL("Could not queue room data");
        }
    };
    send(32);
    pump_until([&] { return received_sizes.size() == 1; });
    REQUIRE(received_sizes == std::vector<std::size_t>{32});

    send(1600);
    send(48);
    pump_until([&] { return received_sizes.size() == 3; });
    CHECK(connected());
    REQUIRE(received_sizes == std::vector<std::size_t>{32, 1600, 48});
    CHECK(peer->mtu <= MaxTunnelUdpPayload);
    CHECK(server->peers[0].mtu <= MaxTunnelUdpPayload);
}
