#include "net_traffic.hpp"
#include "common.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace spinel::net_traffic {

namespace {

bool starts_with(const std::string &s, const char *prefix) {
    return s.rfind(prefix, 0) == 0;
}

bool is_tunnel_name(const std::string &name) {
    return starts_with(name, "tun") || starts_with(name, "tap") ||
           starts_with(name, "utun") || starts_with(name, "wg") ||
           starts_with(name, "tailscale") || starts_with(name, "zt") ||
           starts_with(name, "ppp");
}

void classify_interface(const std::string &name,
                        const std::string &sys_net_root,
                        NetInterfaceRaw &out) {
    std::error_code ec;
    fs::path iface_dir = fs::path(sys_net_root) / name;
    bool has_sysfs = !sys_net_root.empty() && fs::exists(iface_dir, ec);

    bool tun = is_tunnel_name(name);
    if (has_sysfs) {
        if (fs::exists(iface_dir / "tun_flags", ec)) {
            tun = true;
        } else {
            std::string type_str = trim_copy(read_first_line((iface_dir / "type").string()));
            if (type_str == "65534") tun = true;
        }
    }

    bool physical = false;
    if (has_sysfs && !tun) {
        physical = fs::exists(iface_dir / "device", ec);
    }

    bool up = false;
    if (has_sysfs) {
        std::string oper = trim_copy(read_first_line((iface_dir / "operstate").string()));
        up = (oper == "up" || (tun && oper == "unknown"));
    }

    std::string kind = "virtual";
    if (tun) {
        kind = "tunnel";
    } else if (physical) {
        if (fs::exists(iface_dir / "wireless", ec) || fs::exists(iface_dir / "phy80211", ec)) {
            kind = "wifi";
        } else {
            kind = "ethernet";
        }
    }

    out.is_tunnel = tun;
    out.is_physical = physical;
    out.is_up = up;
    out.kind = std::move(kind);
}

void push_history(std::vector<double> &vec, double val, size_t cap) {
    vec.push_back(val);
    if (vec.size() > cap) {
        vec.erase(vec.begin(), vec.begin() + static_cast<std::ptrdiff_t>(vec.size() - cap));
    }
}

}  // namespace

bool is_ignored_interface_name(const std::string &name) {
    if (name.empty() || name == "lo") return true;
    return starts_with(name, "docker") || starts_with(name, "veth") ||
           starts_with(name, "br-") || starts_with(name, "virbr") ||
           starts_with(name, "cni") || starts_with(name, "flannel") ||
           starts_with(name, "podman") || starts_with(name, "kube") ||
           starts_with(name, "ifb");
}

std::vector<NetInterfaceRaw> parse_proc_net_dev(const std::string &content,
                                                const std::string &sys_net_root) {
    std::vector<NetInterfaceRaw> out;
    std::istringstream lines(content);
    std::string line;
    while (std::getline(lines, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string iface = trim_copy(line.substr(0, colon));
        if (is_ignored_interface_name(iface)) continue;

        std::istringstream iss(line.substr(colon + 1));
        uint64_t rx_bytes = 0, rx_pkts = 0, rx_errs = 0, rx_drop = 0,
                 rx_fifo = 0, rx_frame = 0, rx_comp = 0, rx_multi = 0,
                 tx_bytes = 0;
        if (iss >> rx_bytes >> rx_pkts >> rx_errs >> rx_drop >>
            rx_fifo >> rx_frame >> rx_comp >> rx_multi >> tx_bytes) {
            NetInterfaceRaw raw;
            raw.name = iface;
            raw.rx_bytes = rx_bytes;
            raw.tx_bytes = tx_bytes;
            classify_interface(iface, sys_net_root, raw);
            out.push_back(std::move(raw));
        }
    }
    return out;
}

std::string format_compact_rate(double bps) {
    double v = std::max(0.0, bps);
    char buf[32]{};
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (v < kKiB) {
        std::snprintf(buf, sizeof(buf), "%.0fB", v);
    } else if (v < 100.0 * kKiB) {
        std::snprintf(buf, sizeof(buf), "%.1fK", v / kKiB);
    } else if (v < kMiB) {
        std::snprintf(buf, sizeof(buf), "%.0fK", v / kKiB);
    } else if (v < 100.0 * kMiB) {
        std::snprintf(buf, sizeof(buf), "%.1fM", v / kMiB);
    } else if (v < kGiB) {
        std::snprintf(buf, sizeof(buf), "%.0fM", v / kMiB);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2fG", v / kGiB);
    }
    return buf;
}

std::string format_full_rate(double bps) {
    double v = std::max(0.0, bps);
    char buf[48]{};
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (v < kKiB) {
        std::snprintf(buf, sizeof(buf), "%.0f B/s", v);
    } else if (v < kMiB) {
        std::snprintf(buf, sizeof(buf), "%.1f KB/s", v / kKiB);
    } else if (v < kGiB) {
        std::snprintf(buf, sizeof(buf), "%.2f MB/s", v / kMiB);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB/s", v / kGiB);
    }
    return buf;
}

std::string format_byte_volume(uint64_t bytes) {
    double v = static_cast<double>(bytes);
    char buf[48]{};
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    constexpr double kTiB = 1024.0 * 1024.0 * 1024.0 * 1024.0;
    if (v < kKiB) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else if (v < kMiB) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", v / kKiB);
    } else if (v < kGiB) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", v / kMiB);
    } else if (v < kTiB) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", v / kGiB);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f TB", v / kTiB);
    }
    return buf;
}

NetTrafficSnapshot NetTrafficSampler::update_from_raw(const std::vector<NetInterfaceRaw> &raws,
                                                      int64_t now_ms) {
    NetTrafficSnapshot snap;
    bool has_physical = false;
    for (const auto &r : raws) {
        if (r.is_physical) {
            has_physical = true;
            break;
        }
    }

    double dt = 0.0;
    if (prev_sample_ms_ > 0 && now_ms > prev_sample_ms_) {
        double raw_dt = static_cast<double>(now_ms - prev_sample_ms_) / 1000.0;
        if (raw_dt >= 0.05) dt = raw_dt;
    }

    // Track primary interface: prefer counted interfaces, highest live speed, then active/bytes
    int best_score = -1;
    double best_rate = -1.0;
    uint64_t best_bytes = 0;

    for (const auto &r : raws) {
        auto &st = iface_states_[r.name];
        double rx_bps = 0.0;
        double tx_bps = 0.0;

        if (!st.initialized) {
            st.prev_rx = r.rx_bytes;
            st.prev_tx = r.tx_bytes;
            st.base_rx = r.rx_bytes;
            st.base_tx = r.tx_bytes;
            st.initialized = true;
        } else {
            if (r.rx_bytes < st.base_rx) st.base_rx = r.rx_bytes;
            if (r.tx_bytes < st.base_tx) st.base_tx = r.tx_bytes;
            if (dt > 0.0) {
                if (r.rx_bytes >= st.prev_rx) {
                    rx_bps = static_cast<double>(r.rx_bytes - st.prev_rx) / dt;
                }
                if (r.tx_bytes >= st.prev_tx) {
                    tx_bps = static_cast<double>(r.tx_bytes - st.prev_tx) / dt;
                }
            }
            st.prev_rx = r.rx_bytes;
            st.prev_tx = r.tx_bytes;
        }

        uint64_t sess_rx = (r.rx_bytes >= st.base_rx) ? (r.rx_bytes - st.base_rx) : 0;
        uint64_t sess_tx = (r.tx_bytes >= st.base_tx) ? (r.tx_bytes - st.base_tx) : 0;
        bool counted = has_physical ? r.is_physical : true;

        NetInterfaceSnapshot item;
        item.name = r.name;
        item.kind = r.kind;
        item.is_physical = r.is_physical;
        item.is_tunnel = r.is_tunnel;
        item.is_up = r.is_up;
        item.counted_in_total = counted;
        item.rx_bps = rx_bps;
        item.tx_bps = tx_bps;
        item.total_rx_bytes = r.rx_bytes;
        item.total_tx_bytes = r.tx_bytes;
        item.session_rx_bytes = sess_rx;
        item.session_tx_bytes = sess_tx;

        if (r.is_tunnel && (r.is_up || rx_bps > 0.0 || tx_bps > 0.0 || r.rx_bytes > 0 || r.tx_bytes > 0)) {
            snap.has_tunnel_active = true;
        }

        if (counted) {
            snap.rx_bps += rx_bps;
            snap.tx_bps += tx_bps;
            snap.session_rx_bytes += sess_rx;
            snap.session_tx_bytes += sess_tx;
            snap.total_rx_bytes += r.rx_bytes;
            snap.total_tx_bytes += r.tx_bytes;
        }

        int score = (counted ? 4 : 0) + (r.is_up ? 2 : 0) + (r.is_physical ? 1 : 0);
        double rate_sum = rx_bps + tx_bps;
        uint64_t byte_sum = r.rx_bytes + r.tx_bytes;
        if (score > best_score ||
            (score == best_score && (rate_sum > best_rate + 1.0 ||
                                     (rate_sum == best_rate && byte_sum >= best_bytes)))) {
            best_score = score;
            best_rate = rate_sum;
            best_bytes = byte_sum;
            snap.primary_iface = r.name;
            snap.primary_kind = r.kind;
        }

        snap.interfaces.push_back(std::move(item));
    }

    std::sort(snap.interfaces.begin(), snap.interfaces.end(),
              [](const NetInterfaceSnapshot &a, const NetInterfaceSnapshot &b) {
                  if (a.counted_in_total != b.counted_in_total) return a.counted_in_total > b.counted_in_total;
                  if (a.is_up != b.is_up) return a.is_up > b.is_up;
                  double ra = a.rx_bps + a.tx_bps;
                  double rb = b.rx_bps + b.tx_bps;
                  if (ra != rb) return ra > rb;
                  return (a.total_rx_bytes + a.total_tx_bytes) > (b.total_rx_bytes + b.total_tx_bytes);
              });

    prev_sample_ms_ = now_ms;

    if (dt > 0.0 || rx_history_.empty()) {
        push_history(rx_history_, snap.rx_bps, kHistoryCapacity);
        push_history(tx_history_, snap.tx_bps, kHistoryCapacity);
    }

    for (double v : rx_history_) snap.peak_rx_bps = std::max(snap.peak_rx_bps, v);
    for (double v : tx_history_) snap.peak_tx_bps = std::max(snap.peak_tx_bps, v);
    snap.rx_history = rx_history_;
    snap.tx_history = tx_history_;

    return snap;
}

NetTrafficSnapshot NetTrafficSampler::sample_host(int64_t now_ms) {
    std::ifstream ifs("/proc/net/dev");
    if (!ifs.is_open()) {
        return update_from_raw({}, now_ms);
    }
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return update_from_raw(parse_proc_net_dev(content), now_ms);
}

void NetTrafficSampler::reset_session() {
    for (auto &kv : iface_states_) {
        kv.second.base_rx = kv.second.prev_rx;
        kv.second.base_tx = kv.second.prev_tx;
    }
    rx_history_.clear();
    tx_history_.clear();
}

}  // namespace spinel::net_traffic
