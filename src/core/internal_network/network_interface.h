// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <netinet/in.h>
#endif

namespace Network {

enum class HostAdapterKind { Wifi, Ethernet };

struct NetworkInterface {
    std::string name;
    struct in_addr ip_address;
    struct in_addr subnet_mask;
    struct in_addr gateway;
    HostAdapterKind kind{HostAdapterKind::Ethernet};
};

std::vector<NetworkInterface> GetAvailableNetworkInterfaces(bool include_secondary_ipv4 = false);

/// The interface that holds the system's default route, or the first one when none does.
std::optional<NetworkInterface> GetDefaultNetworkInterface(
    const std::vector<NetworkInterface>& interfaces);

struct NetworkInterfaceChoice {
    std::optional<NetworkInterface> chosen;
    /// The saved interface when it is gone or has no IPv4 address, so Automatic is used instead.
    std::string missing;
};

/// The saved interface, or with none saved (Automatic) or a missing one, the default one.
NetworkInterfaceChoice ResolveNetworkInterface(const std::vector<NetworkInterface>& interfaces,
                                               const std::string& saved);

std::optional<NetworkInterface> GetSelectedNetworkInterface();

/// Logs the interface online play uses and its IPv4 address.
void LogSelectedNetworkInterface();

struct HostAdapter {
    in_addr ip_address;
    in_addr subnet_mask;
    in_addr gateway;
    std::string name;
    HostAdapterKind kind;
};

} // namespace Network
