#pragma once

#include <arpa/inet.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace spinel::network {

inline constexpr int fake_ip_route_metric = 42760;
inline constexpr const char *fake_ip_route_protocol = "242";

struct ProxyTunnel {
    std::string interface;
    std::string address;
};

struct ProxyRoute {
    std::string prefix;
    std::string interface;
    std::string protocol;
    int metric = 0;
};

inline bool valid_proxy_interface(const std::string &name) {
    return !name.empty() && name.size() <= 15 && name != "." && name != ".." &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return std::isalnum(c) || c == '_' || c == '-' || c == '.';
           });
}

inline std::string fake_ip_prefix(const std::string &address) {
    in_addr ip{};
    if (inet_pton(AF_INET, address.c_str(), &ip) != 1) return {};
    uint32_t number = ntohl(ip.s_addr);
    if ((number & 0xfffe0000u) != 0xc6120000u) return {};
    return (number & 0x00010000u) ? "198.19.0.0/16" : "198.18.0.0/16";
}

inline bool managed_fake_ip_route(const ProxyRoute &route) {
    return (route.prefix == "198.18.0.0/16" || route.prefix == "198.19.0.0/16") &&
           route.protocol == fake_ip_route_protocol && route.metric == fake_ip_route_metric &&
           valid_proxy_interface(route.interface);
}

// An active TUN with an address in the fake-IP range identifies the proxy's
// packet endpoint. Ambiguous providers require their own routing configuration.
inline std::vector<std::vector<std::string>> plan_fake_ip_routes(
    const std::vector<ProxyTunnel> &tunnels, const std::vector<ProxyRoute> &routes) {
    std::vector<ProxyTunnel> candidates;
    for (const auto &tunnel : tunnels) {
        if (!valid_proxy_interface(tunnel.interface) || fake_ip_prefix(tunnel.address).empty()) continue;
        if (std::none_of(candidates.begin(), candidates.end(), [&](const auto &other) {
            return other.interface == tunnel.interface;
        })) candidates.push_back(tunnel);
    }
    std::string interface, prefix;
    if (candidates.size() == 1) {
        interface = candidates.front().interface;
        prefix = fake_ip_prefix(candidates.front().address);
    }
    bool already_routed = std::any_of(routes.begin(), routes.end(), [&](const auto &route) {
        return !interface.empty() && route.interface == interface && route.prefix == prefix;
    });
    std::vector<std::vector<std::string>> commands;
    for (const auto &route : routes) {
        if (!managed_fake_ip_route(route)) continue;
        if (route.interface == interface && route.prefix == prefix) continue;
        commands.push_back({"route", "del", route.prefix, "dev", route.interface, "proto",
                            fake_ip_route_protocol, "metric", std::to_string(fake_ip_route_metric), "table", "main"});
    }
    if (!interface.empty() && !already_routed) {
        commands.push_back({"route", "add", prefix, "dev", interface, "proto",
                            fake_ip_route_protocol, "metric", std::to_string(fake_ip_route_metric), "table", "main"});
    }
    return commands;
}

}  // namespace spinel::network
