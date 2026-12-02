#include "process_task.hpp"
#include "system_control.hpp"
#include "sys_internal.hpp"
#include "common.hpp"
#include "ime/control.hpp"

#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;

namespace {

bool is_hex_pair(const std::string &s, size_t pos) {
    return pos + 1 < s.size() &&
           std::isxdigit(static_cast<unsigned char>(s[pos])) &&
           std::isxdigit(static_cast<unsigned char>(s[pos + 1]));
}

bool is_mac_at(const std::string &s, size_t pos) {
    if (pos + 17 > s.size()) return false;
    if (pos > 0 && std::isxdigit(static_cast<unsigned char>(s[pos - 1]))) return false;
    if (pos + 17 < s.size() && std::isxdigit(static_cast<unsigned char>(s[pos + 17]))) return false;
    for (int g = 0; g < 6; ++g) {
        if (!is_hex_pair(s, pos + g * 3)) return false;
        if (g < 5 && s[pos + g * 3 + 2] != ':') return false;
    }
    return true;
}

bool proc_running_name(const char *exact_name) {
    std::string out;
    int rc = 1;
    return run_argv_capture({"pgrep", "-x", exact_name}, out, rc) && rc == 0;
}

bool proc_running_pattern(const char *pat) {
    std::string out;
    int rc = 1;
    return run_argv_capture({"pgrep", "-f", pat}, out, rc) && rc == 0;
}

}  // namespace

std::string redact_sensitive_text(const std::string &raw) {
    std::string out;
    out.reserve(raw.size());

    auto is_delim = [](char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
               ch == '"' || ch == '\'' || ch == '&' || ch == ',' || ch == ')';
    };

    std::string lower;
    lower.resize(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        lower[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(raw[i])));
    }

    static const char *kSecretKeys[] = {
        "password=", "password:", "passwd=", "psk=", "wifi-sec.psk:",
        "token=", "secret=", "api_key=", "api_key:", "bearer "
    };

    for (size_t i = 0; i < raw.size();) {
        // 1. Mask /home/<user>
        if (raw.compare(i, 6, "/home/") == 0 && (i == 0 || !std::isalnum(static_cast<unsigned char>(raw[i - 1])))) {
            size_t end = i + 6;
            while (end < raw.size() && raw[end] != '/' && !is_delim(raw[end]) && raw[end] != ':') {
                ++end;
            }
            if (end > i + 6) {
                out += "/home/<REDACTED>";
                i = end;
                continue;
            }
        }

        // 2. Mask URL user[:pass]@host credentials
        if (raw.compare(i, 3, "://") == 0) {
            out += "://";
            i += 3;
            size_t scan = i;
            size_t at_pos = std::string::npos;
            while (scan < raw.size() && raw[scan] != '/' && !is_delim(raw[scan])) {
                if (raw[scan] == '@') {
                    at_pos = scan;
                    break;
                }
                ++scan;
            }
            if (at_pos != std::string::npos && at_pos > i) {
                out += "***@";
                i = at_pos + 1;
            }
            continue;
        }

        // 3. Mask key=secret / key:secret tokens
        bool matched_secret = false;
        for (const char *k : kSecretKeys) {
            size_t klen = std::strlen(k);
            if (lower.compare(i, klen, k) == 0 &&
                (i == 0 || !std::isalnum(static_cast<unsigned char>(lower[i - 1])))) {
                out.append(raw, i, klen);
                i += klen;
                while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) {
                    out += raw[i++];
                }
                while (i < raw.size() && !is_delim(raw[i])) {
                    ++i;
                }
                out += "<REDACTED>";
                matched_secret = true;
                break;
            }
        }
        if (matched_secret) continue;

        // 3b. Mask OpenAI / DeepSeek style API keys (sk-...)
        if (raw.compare(i, 3, "sk-") == 0 &&
            (i == 0 || (!std::isalnum(static_cast<unsigned char>(raw[i - 1])) &&
                        raw[i - 1] != '_' && raw[i - 1] != '-'))) {
            size_t end = i + 3;
            while (end < raw.size() &&
                   (std::isalnum(static_cast<unsigned char>(raw[end])) ||
                    raw[end] == '_' || raw[end] == '-')) {
                ++end;
            }
            if (end - i >= 11) {
                out += "sk-<REDACTED>";
                i = end;
                continue;
            }
        }

        // 4. Mask MAC / BSSID addresses
        if (is_mac_at(raw, i)) {
            out.append(raw, i, 8);  // keep OUI XX:XX:XX
            out += ":**:**:**";
            i += 17;
            continue;
        }

        out += raw[i++];
    }
    return out;
}

GpuDriverUpdateInfo collect_gpu_driver_update_info(GCancellable *cancel) {
    const auto query = [cancel](const std::vector<std::string> &argv) {
        spinel::process::Options options;
        options.argv = argv;
        options.cancel = cancel;
        options.output_limit = 4 * 1024 * 1024;
        options.own_process_group = true;
        return spinel::process::run(options);
    };
    GpuDriverUpdateInfo info;
    std::error_code ec;
    info.kernel_running = trim_copy(read_first_line("/proc/sys/kernel/osrelease", "Linux"));
    if (!info.kernel_running.empty() && !fs::exists("/usr/lib/modules/" + info.kernel_running, ec)) {
        info.reboot_required = true;
    }

    std::map<std::string, std::string> pkg_vers;
    if (has_executable("pacman")) {
        auto installed = query({"pacman", "-Q", "linux", "nvidia-open", "nvidia", "nvidia-utils", "mesa", "vulkan-radeon", "vulkan-intel"});
        const auto q_out = installed.outcome == spinel::process::Outcome::Success ||
                           installed.outcome == spinel::process::Outcome::Failed ? installed.out : "";
        for (const auto &line : split_lines(q_out)) {
            std::istringstream iss(line);
            std::string pkg, ver;
            if (iss >> pkg >> ver) pkg_vers[pkg] = ver;
        }
        if (auto it = pkg_vers.find("linux"); it != pkg_vers.end()) {
            info.kernel_installed = it->second;
        }

        auto updates = query({"pacman", "-Qu"});
        // pacman returns 1 with empty streams when the local index has no updates.
        // Errors, cancellation and timeouts must not become a "latest" result.
        const bool no_updates = updates.outcome == spinel::process::Outcome::Failed &&
            updates.exit_code == 1 && updates.out.empty() && updates.err.empty();
        if (updates.ok() || no_updates) {
            info.updates_total = 0;
            for (const auto &line : split_lines(updates.out)) {
                std::string t = trim_copy(line);
                if (t.empty()) continue;
                ++info.updates_total;
                std::istringstream iss(t);
                std::string pname;
                iss >> pname;
                if (pname == "linux" || pname.rfind("linux-firmware", 0) == 0 ||
                    pname.rfind("nvidia", 0) == 0 || pname.rfind("lib32-nvidia", 0) == 0 ||
                    pname == "mesa" || pname == "lib32-mesa" ||
                    pname.rfind("vulkan-", 0) == 0 || pname.rfind("lib32-vulkan-", 0) == 0) {
                    info.gpu_updates.push_back(t);
                }
            }
        }
    }

    std::vector<std::string> parts;
    std::string nv_mod = trim_copy(read_first_line("/sys/module/nvidia/version", ""));
    if (auto it = pkg_vers.find("nvidia-open"); it != pkg_vers.end()) {
        parts.push_back("NVIDIA Open " + (!nv_mod.empty() ? nv_mod : it->second));
    } else if (auto it2 = pkg_vers.find("nvidia"); it2 != pkg_vers.end()) {
        parts.push_back("NVIDIA " + (!nv_mod.empty() ? nv_mod : it2->second));
    } else if (auto it3 = pkg_vers.find("nvidia-utils"); it3 != pkg_vers.end()) {
        parts.push_back("NVIDIA " + it3->second);
    }
    if (auto it = pkg_vers.find("mesa"); it != pkg_vers.end()) {
        parts.push_back("Mesa " + it->second);
    }
    if (parts.empty()) parts.push_back("DRM / Mesa");
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) info.driver_summary += " · ";
        info.driver_summary += parts[i];
    }
    return info;
}

std::vector<DoctorCheckItem> run_system_health_checks() {
    std::vector<DoctorCheckItem> checks;
    std::error_code ec;

    // 1. Wayland & DRM / Pixman Stack
    {
        const char *wd = std::getenv("WAYLAND_DISPLAY");
        const char *wlr = std::getenv("WLR_RENDERER");
        bool has_dri = false;
        if (fs::is_directory("/dev/dri", ec)) {
            for (const auto &e : fs::directory_iterator("/dev/dri", ec)) {
                if (e.path().filename().string().rfind("renderD", 0) == 0) {
                    has_dri = true;
                    break;
                }
            }
        }
        bool pixman = (wlr && std::string(wlr) == "pixman");
        DoctorCheckItem it;
        it.id = "wayland_drm";
        it.name = "Wayland 与图形渲染";
        if (has_dri) {
            it.status = "ok";
            it.detail = std::string("DRM 硬件渲染节点就绪") + (wd ? (" · WAYLAND=" + std::string(wd)) : "");
        } else if (pixman) {
            it.status = "warn";
            it.detail = "当前运行在虚拟机软件 Pixman 兼容模式（无 3D 硬件加速节点）";
            it.fix_hint = "如需 3D 游戏加速，请在虚拟机开启 VirGL / 显卡直通并在物理机启动";
        } else {
            it.status = "warn";
            it.detail = "未检测到 /dev/dri/renderD* 渲染节点";
            it.fix_hint = "检查显卡驱动加载（amdgpu / i915 / nvidia_drm.modeset=1）";
        }
        checks.push_back(std::move(it));
    }

    // 2. Vulkan 64-bit / 32-bit ICDs
    {
        std::vector<std::string> icds;
        bool has_32 = false;
        fs::path icd_dir = "/usr/share/vulkan/icd.d";
        if (fs::is_directory(icd_dir, ec)) {
            for (const auto &e : fs::directory_iterator(icd_dir, ec)) {
                if (e.path().extension() == ".json") {
                    std::string fn = e.path().filename().string();
                    icds.push_back(fn);
                    if (fn.find("i686") != std::string::npos || fn.find("32") != std::string::npos) {
                        has_32 = true;
                    }
                }
            }
        }
        if (fs::exists("/usr/lib32/libvulkan.so.1", ec) && !icds.empty()) {
            if (fs::exists("/usr/lib32/libGLX_nvidia.so.0", ec)) has_32 = true;
        }
        DoctorCheckItem it;
        it.id = "vulkan_icd";
        it.name = "Vulkan 64/32 位驱动";
        if (icds.empty()) {
            it.status = "fail";
            it.detail = "未发现 /usr/share/vulkan/icd.d/*.json";
            it.fix_hint = "请确认已安装 vulkan-radeon / vulkan-intel / nvidia-utils";
        } else if (!has_32) {
            it.status = "warn";
            it.detail = "已检测到 " + std::to_string(icds.size()) + " 个 ICD，但未确认 32 位 Vulkan 运行时";
            it.fix_hint = "确保启用 [multilib] 并安装 lib32-vulkan-*（影响 Steam/Proton 32 位游戏）";
        } else {
            it.status = "ok";
            it.detail = "已就绪（" + std::to_string(icds.size()) + " 个 ICD，含 32 位兼容库）";
        }
        checks.push_back(std::move(it));
    }

    // 2.5 GPU Driver Versions, Pending Reboot & Package Updates
    {
        GpuDriverUpdateInfo gi = collect_gpu_driver_update_info();
        DoctorCheckItem drv;
        drv.id = "gpu_driver_ver";
        drv.name = "显卡驱动与内核版本";
        drv.detail = gi.driver_summary + " · 内核 " + gi.kernel_running +
                     (!gi.kernel_installed.empty() ? (" (包 " + gi.kernel_installed + ")") : "");
        if (gi.reboot_required) {
            drv.status = "warn";
            drv.fix_hint = "检测到硬盘已升级新版内核/驱动，请重启系统以加载新内核模块";
        } else {
            drv.status = "ok";
        }
        checks.push_back(std::move(drv));

        DoctorCheckItem upd;
        upd.id = "sys_updates";
        upd.name = "系统与显卡驱动更新";
        if (gi.updates_total > 0) {
            upd.status = "warn";
            upd.detail = "发现 " + std::to_string(gi.updates_total) + " 项可升级软件包";
            if (!gi.gpu_updates.empty()) {
                upd.detail += "（含显卡驱动/内核 " + std::to_string(gi.gpu_updates.size()) + " 项）";
            }
            upd.fix_hint = "前往「系统设置 → 系统更新」同步升级软件包与驱动";
        } else if (gi.updates_total < 0) {
            upd.status = "warn";
            upd.detail = "未能读取本地软件源的更新状态";
            upd.fix_hint = "检查软件包数据库后，在「系统设置 → 系统更新」重新读取";
        } else {
            upd.status = "ok";
            upd.detail = "已对照本地软件源索引，内核与显卡驱动均为最新";
        }
        checks.push_back(std::move(upd));
    }

    // 3. PipeWire Audio Stack
    {
        bool has_wp = has_executable("wpctl");
        bool pw_up = proc_running_name("pipewire") && proc_running_name("wireplumber");
        DoctorCheckItem it;
        it.id = "pipewire";
        it.name = "PipeWire 音频与 WirePlumber";
        if (has_wp && pw_up) {
            it.status = "ok";
            it.detail = "PipeWire 与 WirePlumber 运行正常";
        } else if (has_wp) {
            it.status = "warn";
            it.detail = "wpctl 已安装，但用户态 pipewire/wireplumber 守护未运行";
            it.fix_hint = "运行 systemctl --user restart pipewire wireplumber";
        } else {
            it.status = "fail";
            it.detail = "缺少 WirePlumber (wpctl) 组件";
            it.fix_hint = "请通过 pacman 安装 pipewire pipewire-pulse wireplumber";
        }
        checks.push_back(std::move(it));
    }

    // 4. Polkit & XDG Portals
    {
        bool pk_up = proc_running_pattern("polkit-gnome-authentication-agent-1");
        bool pk_in_session = false;
        if (pk_up) {
            std::string p_out;
            int p_rc = 1;
            if (run_argv_capture({"pgrep", "-f", "polkit-gnome-authentication-agent-1"}, p_out, p_rc) && p_rc == 0) {
                for (const auto &pid_str : split_lines(p_out)) {
                    std::string tpid = trim_copy(pid_str);
                    if (tpid.empty()) continue;
                    std::ifstream cg("/proc/" + tpid + "/cgroup");
                    std::string cg_txt((std::istreambuf_iterator<char>(cg)), std::istreambuf_iterator<char>());
                    if (cg_txt.find("session-") != std::string::npos) {
                        pk_in_session = true;
                        break;
                    }
                }
            }
        }
        bool pt_up = proc_running_pattern("xdg-desktop-portal");
        DoctorCheckItem it;
        it.id = "portals_polkit";
        it.name = "权限弹窗与 Portal 授权";
        if (pk_up && pk_in_session && pt_up) {
            it.status = "ok";
            it.detail = "Polkit 提权弹窗（图形会话已绑定）与 xdg-desktop-portal 运行中";
        } else if (pk_up && !pk_in_session) {
            it.status = "warn";
            it.detail = "Polkit 代理当前未绑定图形登录会话 (user@.service)，pkexec 会报 /dev/tty 错误";
            it.fix_hint = "请注销或重启桌面，让 labwc 会话自启恢复图形认证弹窗";
        } else {
            it.status = "warn";
            it.detail = std::string(pk_up ? "Polkit 正常" : "Polkit Agent 未运行") + " · " +
                        (pt_up ? "Portal 正常" : "xdg-desktop-portal 未运行");
            it.fix_hint = "可在「权限与安全」页点击重启 Polkit 或刷新 Portal";
        }
        checks.push_back(std::move(it));
    }

    // 5. First-party IME readiness and notification service
    {
        bool ime_up = spinel::ime::query_native_input().running;
        bool mako_up = proc_running_name("mako");
        DoctorCheckItem it;
        it.id = "ime_notify";
        it.name = "中文输入法与通知服务";
        if (ime_up && mako_up) {
            it.status = "ok";
            it.detail = "Spinel 输入法 与 Mako 通知守护均在运行";
        } else {
            it.status = "warn";
            it.detail = std::string(ime_up ? "Spinel 输入法正常" : "Spinel 输入法未运行") + " · " +
                        (mako_up ? "Mako 正常" : "Mako 未运行");
            it.fix_hint = "可在「外观与输入法」点重启输入法，或执行 spinel-ime-session --restart";
        }
        checks.push_back(std::move(it));
    }

    // 6. zram & Power Profiles
    {
        bool zram = !trim_copy(run_cmd_capture("swapon --noheadings --show=NAME 2>/dev/null")).empty();
        bool ppd = has_executable("powerprofilesctl");
        DoctorCheckItem it;
        it.id = "mem_power";
        it.name = "zram 内存压缩与电源调度";
        if (zram && ppd) {
            it.status = "ok";
            it.detail = "zram 已激活 · power-profiles-daemon 可用";
        } else {
            it.status = "warn";
            it.detail = std::string(zram ? "zram 已激活" : "zram 未激活") + " · " +
                        (ppd ? "电源调度可用" : "缺少 powerprofilesctl");
            it.fix_hint = "检查 systemd-zram-setup@zram0 与 power-profiles-daemon 服务状态";
        }
        checks.push_back(std::move(it));
    }

    // 7. Network & Steam
    {
        TelemetrySnapshot tel = collect_telemetry();
        bool has_steam = has_executable("steam");
        bool has_net = (tel.net != "未连接" && !tel.net.empty());
        DoctorCheckItem it;
        it.id = "net_steam";
        it.name = "网络连接与 Steam 就绪度";
        if (has_net && has_steam) {
            it.status = "ok";
            it.detail = "网络 (" + tel.net + ") · Steam 客户端已安装";
        } else if (has_net) {
            it.status = "warn";
            it.detail = "网络 (" + tel.net + ") · 专有 Steam 尚未安装（开源合规定制）";
            it.fix_hint = "在应用商店点击「Steam」一键在线安装即可畅玩";
        } else {
            it.status = "warn";
            it.detail = std::string("当前网络未连接") + (has_steam ? " · Steam 已安装" : " · Steam 未安装");
            it.fix_hint = "请在「Wi-Fi 与网络」连接网络或配置系统代理";
        }
        checks.push_back(std::move(it));
    }

    // 8. Spinel AI OS Bus & MCP Gateway
    {
        const char *xdg = std::getenv("XDG_RUNTIME_DIR");
        fs::path rt_base = (xdg && *xdg) ? fs::path(xdg) : (fs::path("/run/user") / std::to_string(::getuid()));
        bool sock_ok = fs::exists(rt_base / "spinelos/agent.sock", ec);
        bool mcp_ok = has_executable("spinel-os-mcp") || fs::exists("/usr/local/bin/spinel-os-mcp", ec);
        bool ctl_ok = has_executable("spinel-agent-ctl") || fs::exists("/usr/local/bin/spinel-agent-ctl", ec);
        bool cap_ok = has_executable("grim");
        bool sb_ok = has_executable("bwrap");
        DoctorCheckItem it;
        it.id = "ai_os_mcp";
        it.name = "AI OS 总线与 MCP 网关";
        if (sock_ok && mcp_ok && ctl_ok) {
            it.status = (cap_ok && sb_ok) ? "ok" : "warn";
            it.detail = std::string("agent_bus 在线 · spinel-os-mcp / spinel-agent-ctl 就绪") +
                        (cap_ok ? " · grim 可截图" : " · 缺 grim") +
                        (sb_ok ? " · 平行沙箱可用" : " · 缺 bwrap");
            if (!cap_ok || !sb_ok) {
                it.fix_hint = "运行 spinel-agent-ctl doctor 查看缺失的可选系统依赖";
            }
        } else {
            it.status = "warn";
            it.detail = std::string(sock_ok ? "agent_bus 在线" : "agent_bus 未监听") + " · " +
                        (mcp_ok ? "MCP 网关就绪" : "缺 spinel-os-mcp") + " · " +
                        (ctl_ok ? "CTL 就绪" : "缺 spinel-agent-ctl");
            it.fix_hint = "执行 ./scripts/dev-deploy.sh 部署最新版并运行 spinel-agent-ctl doctor 自检";
        }
        checks.push_back(std::move(it));
    }

    return checks;
}

std::string build_redacted_diagnostic_report() {
    auto checks = run_system_health_checks();
    std::time_t now = std::time(nullptr);
    std::tm tmv{};
    localtime_r(&now, &tmv);
    char tbuf[64]{};
    std::strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S %Z", &tmv);

    TelemetrySnapshot tel = collect_telemetry();
    ProxyConfig proxy = load_proxy_config();

    std::ostringstream report;
    report << "=====================================================\n"
           << "Spinel OS Doctor Diagnostic Report (Redacted)\n"
           << "Generated: " << tbuf << "\n"
           << "Kernel:    " << tel.kernel << "\n"
           << "GPU:       " << tel.gpu << "\n"
           << "Memory:    " << tel.mem << "\n"
           << "Mode:      " << (tel.is_live ? "Live ISO" : "Installed Disk") << "\n"
           << "Proxy:     " << (proxy.enabled ? ("enabled (" + proxy.http_proxy + " / " + proxy.socks_proxy + ")") : "disabled") << "\n"
           << "=====================================================\n\n"
           << "[Health Checks]\n";
    for (const auto &c : checks) {
        report << " - [" << c.status << "] " << c.name << ": " << c.detail << "\n";
        if (!c.fix_hint.empty()) {
            report << "     hint: " << c.fix_hint << "\n";
        }
    }
    report << "\n" << sys_internal::collect_logs_bundle_text("system")
           << "\n\n" << sys_internal::collect_logs_bundle_text("compositor")
           << "\n\n" << sys_internal::collect_logs_bundle_text("shell")
           << "\n\n" << sys_internal::collect_logs_bundle_text("apps") << "\n";
    return redact_sensitive_text(report.str());
}

std::string collect_doctor_summary_json() {
    auto checks = run_system_health_checks();
    int ok_c = 0, warn_c = 0, fail_c = 0;
    std::ostringstream oss;
    oss << "{\"checks\":[";
    for (size_t i = 0; i < checks.size(); ++i) {
        if (i > 0) oss << ",";
        const auto &c = checks[i];
        if (c.status == "ok") ++ok_c;
        else if (c.status == "warn") ++warn_c;
        else ++fail_c;
        oss << "{"
            << "\"id\":\"" << json_escape(c.id) << "\","
            << "\"name\":\"" << json_escape(c.name) << "\","
            << "\"status\":\"" << json_escape(c.status) << "\","
            << "\"detail\":\"" << json_escape(c.detail) << "\","
            << "\"fix_hint\":\"" << json_escape(c.fix_hint) << "\""
            << "}";
    }
    oss << "],\"ok_count\":" << ok_c
        << ",\"warn_count\":" << warn_c
        << ",\"fail_count\":" << fail_c << "}";
    return oss.str();
}

std::string collect_redacted_logs_tail(const std::string &source, size_t max_lines) {
    std::string raw = sys_internal::collect_logs_bundle_text(source);
    std::vector<std::string> lines = split_lines(raw);
    if (lines.size() > max_lines) {
        lines.erase(lines.begin(), lines.end() - static_cast<std::ptrdiff_t>(max_lines));
    }
    std::ostringstream oss;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) oss << '\n';
        oss << lines[i];
    }
    return redact_sensitive_text(oss.str());
}

void push_doctor_report(AppState *state) {
    if (!state || (!state->doctor_view && !state->settings_view)) return;
    std::string script = "window.__spinelDoctorData && window.__spinelDoctorData(" + collect_doctor_summary_json() + ");";
    if (state->doctor_view) eval_js(state->doctor_view, script);
    if (state->settings_view) eval_js(state->settings_view, script);
}

void export_diagnostic_report(AppState *state) {
    std::time_t now = std::time(nullptr);
    std::tm tmv{};
    localtime_r(&now, &tmv);
    char fname[64]{};
    std::strftime(fname, sizeof(fname), "SpinelOS-Doctor-%Y%m%d-%H%M%S.txt", &tmv);

    fs::path out_path = fs::path(home_dir()) / "Desktop" / fname;
    bool ok = write_text_file(out_path.string(), build_redacted_diagnostic_report());
    append_app_log(ok ? ("[Doctor] 已导出脱敏诊断报告: " + out_path.string()) : "[Doctor] 导出诊断报告失败");
    if (state) {
        std::string script = "window.__spinelDoctorExported && window.__spinelDoctorExported(" +
            std::string(ok ? "true" : "false") + ",\"" + json_escape(out_path.string()) + "\");";
        if (state->doctor_view) eval_js(state->doctor_view, script);
        if (state->settings_view) eval_js(state->settings_view, script);
    }
}
