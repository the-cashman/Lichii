// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <fstream>
#include <sstream>
#include <vector>
#include <numeric>
#include <ranges>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#elif defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__)
#include <cerrno>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>
#elif defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <net/if.h>
#include <net/route.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/route.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <arpa/inet.h>
#include <netdb.h>
#endif

#ifdef __APPLE__
#include <unordered_set>
#include <SystemConfiguration/SystemConfiguration.h>
#endif

#include "common/common_types.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/internal_network/emu_net_state.h"
#include "core/internal_network/network.h"
#include "core/internal_network/network_interface.h"

namespace Network {

#ifdef _WIN32

std::vector<Network::NetworkInterface> GetAvailableNetworkInterfaces(bool include_secondary_ipv4) {

    ULONG buf_size = 0;
    if (GetAdaptersAddresses(
            AF_INET, GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS,
            nullptr, nullptr, &buf_size) != ERROR_BUFFER_OVERFLOW) {
        LOG_ERROR(Network, "GetAdaptersAddresses(overrun probe) failed");
        return {};
    }

    std::vector<u8> buffer(buf_size, 0);
    auto* addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());

    if (GetAdaptersAddresses(
            AF_INET, GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS,
            nullptr, addrs, &buf_size) != NO_ERROR) {
        LOG_ERROR(Network, "GetAdaptersAddresses(data) failed");
        return {};
    }

    std::vector<Network::NetworkInterface> result;

    for (auto* a = addrs; a; a = a->Next) {

        if (a->OperStatus != IfOperStatusUp)
            continue;

        in_addr gw{.S_un{.S_addr{0}}};
        if (a->FirstGatewayAddress && a->FirstGatewayAddress->Address.lpSockaddr &&
            a->FirstGatewayAddress->Address.lpSockaddr->sa_family == AF_INET)
            gw = reinterpret_cast<sockaddr_in*>(a->FirstGatewayAddress->Address.lpSockaddr)
                     ->sin_addr;

        for (auto* unicast = a->FirstUnicastAddress; unicast;
             unicast = include_secondary_ipv4 ? unicast->Next : nullptr) {
            const auto* address = unicast->Address.lpSockaddr;
            if (!address || address->sa_family != AF_INET)
                continue;
            ULONG mask_raw = 0;
            if (ConvertLengthToIpv4Mask(unicast->OnLinkPrefixLength, &mask_raw) != NO_ERROR)
                continue;
            result.emplace_back(Network::NetworkInterface{
                .name = Common::UTF16ToUTF8(std::wstring{a->FriendlyName}),
                .ip_address = reinterpret_cast<const sockaddr_in*>(address)->sin_addr,
                .subnet_mask = {.S_un{.S_addr{mask_raw}}},
                .gateway = gw,
                .kind = a->IfType == IF_TYPE_IEEE80211 ? HostAdapterKind::Wifi
                                                        : HostAdapterKind::Ethernet,
            });
        }
    }

    return result;
}

#else

#ifdef __APPLE__
/// BSD names of the Wi-Fi interfaces. getifaddrs reports them as IFT_ETHER, so only
/// SystemConfiguration can tell them apart from wired ones.
static std::unordered_set<std::string> GetWifiInterfaceNames() {
    std::unordered_set<std::string> names;
    const CFArrayRef interfaces = SCNetworkInterfaceCopyAll();
    if (interfaces == nullptr) {
        return names;
    }
    for (CFIndex i = 0; i < CFArrayGetCount(interfaces); ++i) {
        const auto iface =
            static_cast<SCNetworkInterfaceRef>(const_cast<void*>(CFArrayGetValueAtIndex(interfaces, i)));
        const CFStringRef type = SCNetworkInterfaceGetInterfaceType(iface);
        const CFStringRef bsd_name = SCNetworkInterfaceGetBSDName(iface);
        if (type == nullptr || bsd_name == nullptr ||
            !CFEqual(type, kSCNetworkInterfaceTypeIEEE80211)) {
            continue;
        }
        char name[IFNAMSIZ]{};
        if (CFStringGetCString(bsd_name, name, sizeof(name), kCFStringEncodingUTF8)) {
            names.emplace(name);
        }
    }
    CFRelease(interfaces);
    return names;
}
#endif

#if defined(__ANDROID__) || defined(__linux__) || defined(__APPLE__)
/// IPv4 address of a getifaddrs sockaddr. macOS netmasks can be shorter than sockaddr_in
/// (sa_len 5 or 7), so only sa_len bytes are copied there.
static in_addr ToInAddr(const struct sockaddr* addr) {
    struct sockaddr_in sin{};
#ifdef __APPLE__
    std::memcpy(&sin, addr, std::min<size_t>(addr->sa_len, sizeof(sin)));
#else
    std::memcpy(&sin, addr, sizeof(sin));
#endif
    return sin.sin_addr;
}
#endif

std::vector<Network::NetworkInterface> GetAvailableNetworkInterfaces(bool) {
#if defined(__ANDROID__) || defined(__linux__) || defined(__APPLE__)
    struct ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0) {
        LOG_ERROR(Network, "getifaddrs: {}", std::strerror(errno));
        return {};
    }

    // TODO: This is still horrible, it was worse before (somehow)
    struct RoutingEntry {
        std::string iface_name;
        u32 dest;
        u32 gateway;
        u32 flags;
    };
    std::vector<RoutingEntry> routes{};
#if defined(__ANDROID__) || defined(__APPLE__)
    // Even through Linux based, we can't reliably obtain routing information from there :(
#else
    if (std::ifstream file("/proc/net/route"); file.is_open()) {
        file.ignore((std::numeric_limits<std::streamsize>::max)(), '\n'); //ignore header
        for (std::string line; std::getline(file, line);) {
            std::istringstream iss{line};
            RoutingEntry info{};
            iss >> info.iface_name >> std::hex
                >> info.dest >> info.gateway >> info.flags;
            routes.emplace_back(info);
        }
    } else {
        LOG_WARNING(Network, "\"/proc/net/route\" not found - using gateway 0");
    }
#endif
#ifdef __APPLE__
    const auto wifi_names = GetWifiInterfaceNames();
#endif
    std::vector<Network::NetworkInterface> ifaces;
    for (auto ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_netmask == nullptr /* Have a netmask and address */
        || ifa->ifa_addr->sa_family != AF_INET /* Must be of kind AF_INET */
        || (ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) /* Not loopback */
            continue;
        // Just use 0 as the gateway address if not found OR routes are empty :)
        auto const it = std::ranges::find_if(routes, [&ifa](auto const& e) {
            return e.iface_name == ifa->ifa_name
                && e.dest == 0 // not the default route
                && (e.flags & 0x02) != 0; // flag RTF_GATEWAY (defined in <linux/route.h>)
        });
        in_addr gw; // Solaris defines s_addr as a macro, can't use special C++ shenanigans here
        gw.s_addr = it != routes.end() ? it->gateway : 0;
        ifaces.emplace_back(Network::NetworkInterface{
            .name = ifa->ifa_name,
            .ip_address = ToInAddr(ifa->ifa_addr),
            .subnet_mask = ToInAddr(ifa->ifa_netmask),
            .gateway = gw,
#ifdef __APPLE__
            .kind = wifi_names.contains(ifa->ifa_name) ? HostAdapterKind::Wifi
                                                       : HostAdapterKind::Ethernet,
#endif
        });
    }
    freeifaddrs(ifaddr);
    return ifaces;
#elif defined(__FreeBSD__)
    std::vector<Network::NetworkInterface> ifaces;
    int fd = ::socket(PF_ROUTE, SOCK_RAW, AF_UNSPEC);
    if (fd < 0) {
        LOG_ERROR(Network, "socket: {}", std::strerror(errno));
        return {};
    }

    size_t bufsz = 0;
    int mib[6] = {
        CTL_NET, PF_ROUTE, 0,
        AF_UNSPEC, NET_RT_IFLIST, 0
    };
    if (::sysctl(mib, sizeof(mib) / sizeof(mib[0]), nullptr, &bufsz, nullptr, 0) < 0) {
        LOG_ERROR(Network, "sysctl.1: {}", std::strerror(errno));
        ::close(fd);
        return {};
    }
    std::vector<char> buf(bufsz);
    if (::sysctl(mib, sizeof(mib) / sizeof(mib[0]), buf.data(), &bufsz, nullptr, 0) < 0) {
        LOG_ERROR(Network, "sysctl.2: {}", std::strerror(errno));
        ::close(fd);
        return {};
    }

    struct rt_msghdr const *rtm = NULL;
    for (char *next = buf.data(); next < buf.data() + bufsz; next += rtm->rtm_msglen) {
        rtm = (struct rt_msghdr const *)next;
        if (rtm->rtm_type == RTM_IFINFO) {
            struct if_msghdr const* ifm = (struct if_msghdr const *)rtm;
            size_t msglen = rtm->rtm_msglen - sizeof(*ifm);
            char const* p = (char const*)(ifm + 1);

            Network::NetworkInterface iface{};
            for (size_t i = 0; i < RTAX_MAX; i++)
                if ((ifm->ifm_addrs & (1 << i)) != 0) {
                    struct sockaddr const* sa = reinterpret_cast<struct sockaddr const*>(p);
                    if (msglen == 0 || msglen < SA_SIZE(sa))
                        break;
                    if (i == RTA_NETMASK && sa->sa_family == AF_LINK) {
                        size_t namelen = 0;
                        struct sockaddr_dl const* sdl = reinterpret_cast<struct sockaddr_dl const*>(sa);
                        ::link_ntoa_r(sdl, nullptr, &namelen);
                        iface.name = std::string(namelen, ' ');
                        ::link_ntoa_r(sdl, iface.name.data(), &namelen);
                        std::memcpy(&iface.ip_address, sa, sizeof(struct sockaddr_in));
                    }
                    msglen -= SA_SIZE(sa);
                    p += SA_SIZE(sa);
                }
            ifaces.push_back(iface);
        }
    }
    ::close(fd);
    return ifaces;
#else
    return {};
#endif
}

#endif // _WIN32

namespace {

/// The local address the system sends from to a public address, which the default route decides.
/// Connecting a UDP socket only looks the route up; it sends nothing.
std::optional<in_addr> DefaultRouteAddress() {
#ifdef _WIN32
    WSADATA wsa_data{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        return std::nullopt;
    }
    SCOPE_EXIT {
        WSACleanup();
    };
    const SOCKET fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd == INVALID_SOCKET) {
        return std::nullopt;
    }
    SCOPE_EXIT {
        closesocket(fd);
    };
    int length = sizeof(sockaddr_in);
#else
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return std::nullopt;
    }
    SCOPE_EXIT {
        close(fd);
    };
    socklen_t length = sizeof(sockaddr_in);
#endif
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    remote.sin_addr.s_addr = htonl(0x08080808);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) != 0) {
        return std::nullopt;
    }
    sockaddr_in local{};
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) != 0 ||
        local.sin_addr.s_addr == 0) {
        return std::nullopt;
    }
    return local.sin_addr;
}

} // namespace

std::optional<NetworkInterface> GetDefaultNetworkInterface(
    const std::vector<NetworkInterface>& interfaces) {
    if (interfaces.empty()) {
        return std::nullopt;
    }
    if (const auto address = DefaultRouteAddress()) {
        const auto has_address = [&address](const auto& iface) {
            return iface.ip_address.s_addr == address->s_addr;
        };
        if (const auto found = std::ranges::find_if(interfaces, has_address);
            found != interfaces.end()) {
            return *found;
        }
        // The route may leave from an adapter's secondary address, which the list leaves out.
        const auto all = GetAvailableNetworkInterfaces(true);
        if (const auto found = std::ranges::find_if(all, has_address); found != all.end()) {
            return *found;
        }
    }
    const auto with_gateway = std::ranges::find_if(
        interfaces, [](const auto& iface) { return iface.gateway.s_addr != 0; });
    return with_gateway != interfaces.end() ? *with_gateway : interfaces.front();
}

NetworkInterfaceChoice ResolveNetworkInterface(const std::vector<NetworkInterface>& interfaces,
                                               const std::string& saved) {
    if (!saved.empty()) {
        const auto found = std::ranges::find_if(
            interfaces, [&saved](const auto& iface) { return iface.name == saved; });
        if (found != interfaces.end()) {
            return {*found, {}};
        }
    }
    return {GetDefaultNetworkInterface(interfaces), saved};
}

std::optional<NetworkInterface> GetSelectedNetworkInterface() {
    const auto choice = ResolveNetworkInterface(GetAvailableNetworkInterfaces(),
                                                Settings::values.network_interface.GetValue());
    if (!choice.missing.empty()) {
        // Only print the warning once to avoid log spam
        static bool print_warning = true;
        if (print_warning) {
            LOG_WARNING(Network, "Network interface \"{}\" is unavailable, using {}",
                        choice.missing, choice.chosen ? choice.chosen->name : "none");
            print_warning = false;
        }
    } else if (!choice.chosen) {
        LOG_WARNING(Network, "No interfaces");
    }
    return choice.chosen;
}

void LogSelectedNetworkInterface() {
    const auto& saved = Settings::values.network_interface.GetValue();
    const auto choice = ResolveNetworkInterface(GetAvailableNetworkInterfaces(), saved);
    if (!choice.chosen) {
        LOG_INFO(Network, "Network interface: none with an IPv4 address");
        return;
    }
    const char* how = !choice.missing.empty() ? "automatic, the saved one is unavailable"
                      : saved.empty()         ? "automatic"
                                              : "selected";
    LOG_INFO(Network, "Network interface: {} {} ({})", choice.chosen->name,
             IPv4AddressToString(TranslateIPv4(choice.chosen->ip_address)), how);
}

} // namespace Network
