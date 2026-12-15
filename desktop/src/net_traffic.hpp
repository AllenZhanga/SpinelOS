#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace spinel::net_traffic {

struct NetInterfaceRaw {
    std::string name;
    uint64_t rx_bytes = 0;
    uint64_t tx_bytes = 0;
    bool is_physical = false;
    bool is_tunnel = false;
    bool is_up = false;
    std::string kind = "virtual";  // "ethernet" | "wifi" | "tunnel" | "virtual"
};

struct NetInterfaceSnapshot {
    std::string name;
    std::string kind = "virtual";
    bool is_physical = false;
    bool is_tunnel = false;
    bool is_up = false;
    bool counted_in_total = false;
    double rx_bps = 0.0;
    double tx_bps = 0.0;
    uint64_t total_rx_bytes = 0;
    uint64_t total_tx_bytes = 0;
    uint64_t session_rx_bytes = 0;
    uint64_t session_tx_bytes = 0;
};

struct NetTrafficSnapshot {
    double rx_bps = 0.0;
    double tx_bps = 0.0;
    double peak_rx_bps = 0.0;
    double peak_tx_bps = 0.0;
    uint64_t session_rx_bytes = 0;
    uint64_t session_tx_bytes = 0;
    uint64_t total_rx_bytes = 0;
    uint64_t total_tx_bytes = 0;
    std::string primary_iface;
    std::string primary_kind = "ethernet";
    bool has_tunnel_active = false;
    std::vector<NetInterfaceSnapshot> interfaces;
    std::vector<double> rx_history;
    std::vector<double> tx_history;
};

bool is_ignored_interface_name(const std::string &name);

std::vector<NetInterfaceRaw> parse_proc_net_dev(
    const std::string &content,
    const std::string &sys_net_root = "/sys/class/net");

std::string format_compact_rate(double bps);
std::string format_full_rate(double bps);
std::string format_byte_volume(uint64_t bytes);

class NetTrafficSampler {
public:
    static constexpr size_t kHistoryCapacity = 60;

    NetTrafficSnapshot update_from_raw(const std::vector<NetInterfaceRaw> &raws, int64_t now_ms);
    NetTrafficSnapshot sample_host(int64_t now_ms);
    void reset_session();

private:
    struct IfaceState {
        uint64_t prev_rx = 0;
        uint64_t prev_tx = 0;
        uint64_t base_rx = 0;
        uint64_t base_tx = 0;
        bool initialized = false;
    };

    int64_t prev_sample_ms_ = 0;
    std::map<std::string, IfaceState> iface_states_;
    std::vector<double> rx_history_;
    std::vector<double> tx_history_;
};

}  // namespace spinel::net_traffic
