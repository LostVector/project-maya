// Which network link the expert server and the lead use, and which peers the server accepts.
#pragma once

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>

#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace maya::ds4::expert_server {

inline constexpr const char* default_interface = "thunderbolt0";

// A Linux interface name that is safe to put in a /sys/class/net path.
inline bool valid_interface(std::string_view name) {
    if (name.empty() || name.size() >= IF_NAMESIZE || name == "." || name == "..") return false;
    for (const char c : name)
        if (c == '/' || c <= ' ' || c == 127) return false;
    return true;
}

inline bool thunderbolt_interface(std::string_view name) { return name.starts_with("thunderbolt"); }

// The server only talks to link-local peers, so it is never reachable through a router. By default it accepts
// them on any thunderbolt* interface (a direct cable). A named interface is matched exactly; one that is not a
// Thunderbolt link may be shared with other hosts, so it needs an explicit peer allowlist.
class PeerPolicy {
public:
    bool set_interface(const char* name) {
        if (!name || !valid_interface(name)) return false;
        interface_ = name;
        return true;
    }

    bool allow(const char* peer) {
        in6_addr address{};
        if (!peer || inet_pton(AF_INET6, peer, &address) != 1 || !IN6_IS_ADDR_LINKLOCAL(&address)) return false;
        allowed_.push_back(address);
        return true;
    }

    // Empty when the policy can serve; otherwise the reason it cannot.
    std::string problem() const {
        if (!interface_.empty() && !thunderbolt_interface(interface_) && allowed_.empty())
            return "--interface " + interface_ + " is not a Thunderbolt link: name the lead with --allow-peer";
        return {};
    }

    bool admits(const in6_addr& peer, std::string_view arrived_on) const {
        if (!IN6_IS_ADDR_LINKLOCAL(&peer)) return false;
        if (interface_.empty() ? !thunderbolt_interface(arrived_on) : arrived_on != interface_) return false;
        if (allowed_.empty()) return true;
        for (const auto& address : allowed_)
            if (std::memcmp(&address, &peer, sizeof(peer)) == 0) return true;
        return false;
    }

    // For log lines: the configured interface, or the default the lead uses.
    const char* shown_interface() const { return interface_.empty() ? default_interface : interface_.c_str(); }

private:
    std::string interface_;
    std::vector<in6_addr> allowed_;
};

}  // namespace maya::ds4::expert_server
