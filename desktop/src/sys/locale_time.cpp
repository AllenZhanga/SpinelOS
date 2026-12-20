#include "system_control.hpp"
#include "sys_internal.hpp"
#include "common.hpp"
#include "native_shell.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::map<std::string, std::string> parse_kv(const std::string &payload) {
    std::map<std::string, std::string> kv;
    for (const auto &line : split_lines(payload)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[trim_copy(line.substr(0, eq))] = line.substr(eq + 1);
    }
    return kv;
}

std::string normalize_locale_key(const std::string &loc) {
    std::string low;
    low.reserve(loc.size());
    for (unsigned char c : loc) {
        low.push_back(static_cast<char>(std::tolower(c)));
    }
    auto dot = low.find('.');
    if (dot != std::string::npos) {
        std::string enc = low.substr(dot + 1);
        std::string clean_enc;
        for (char c : enc) {
            if (c != '-' && c != '_') clean_enc.push_back(c);
        }
        return low.substr(0, dot + 1) + clean_enc;
    }
    return low;
}

bool check_sudo_nopass() {
    std::string out;
    int rc = 1;
    return run_argv_capture({"sudo", "-n", "true"}, out, rc) && rc == 0;
}

bool run_privileged_argv(const std::vector<std::string> &args,
                         const std::string &password,
                         std::string &out,
                         int &rc,
                         bool &need_auth_out) {
    need_auth_out = false;
    if (password.empty()) {
        if (check_sudo_nopass()) {
            std::vector<std::string> cmd = {"sudo", "-n"};
            cmd.insert(cmd.end(), args.begin(), args.end());
            return run_argv_capture(cmd, out, rc) && rc == 0;
        }
        if (run_argv_capture(args, out, rc) && rc == 0) {
            return true;
        }
        need_auth_out = true;
        if (out.empty()) out = "需要当前用户管理员密码（sudo）以修改系统日期、时区或语言设置。";
        return false;
    }
    std::vector<std::string> cmd = {"sudo", "-S", "-p", ""};
    cmd.insert(cmd.end(), args.begin(), args.end());
    bool ok = run_argv_stdin_capture(cmd, password, out, rc) && rc == 0;
    if (!ok && rc != 0 &&
        (out.find("incorrect password") != std::string::npos ||
         out.find("Sorry, try again") != std::string::npos ||
         out.find("authentication failure") != std::string::npos)) {
        need_auth_out = true;
    }
    return ok;
}

const std::vector<std::string> &get_cached_timezones() {
    static std::once_flag once;
    static std::vector<std::string> zones;
    std::call_once(once, []() {
        std::string out;
        int rc = 1;
        if (run_argv_capture({"timedatectl", "list-timezones"}, out, rc) && rc == 0) {
            for (const auto &line : split_lines(out)) {
                std::string z = trim_copy(line);
                if (is_valid_timezone_name(z)) zones.push_back(std::move(z));
            }
        }
        if (zones.empty()) {
            zones = {
                "Asia/Shanghai", "Asia/Hong_Kong", "Asia/Taipei", "Asia/Tokyo",
                "Asia/Seoul", "Asia/Singapore", "Europe/London", "Europe/Berlin",
                "Europe/Paris", "America/New_York", "America/Chicago",
                "America/Los_Angeles", "Australia/Sydney", "UTC"
            };
        }
    });
    return zones;
}

std::vector<std::string> read_installed_locales() {
    std::vector<std::string> installed;
    std::string out;
    int rc = 1;
    if (run_argv_capture({"locale", "-a"}, out, rc) && rc == 0) {
        for (const auto &line : split_lines(out)) {
            std::string l = trim_copy(line);
            if (!l.empty()) installed.push_back(std::move(l));
        }
    }
    return installed;
}

std::string read_configured_locale() {
    std::ifstream ifs("/etc/locale.conf");
    std::string line;
    while (std::getline(ifs, line)) {
        std::string t = trim_copy(line);
        if (t.rfind("LANG=", 0) == 0) {
            std::string v = trim_copy(t.substr(5));
            if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
                v = v.substr(1, v.size() - 2);
            }
            if (!v.empty()) return v;
        }
    }
    std::string out;
    int rc = 1;
    if (run_argv_capture({"localectl", "status"}, out, rc) && rc == 0) {
        for (const auto &l : split_lines(out)) {
            auto pos = l.find("LANG=");
            if (pos != std::string::npos) {
                std::string v = trim_copy(l.substr(pos + 5));
                auto sp = v.find_first_of(" \t");
                if (sp != std::string::npos) v = v.substr(0, sp);
                if (!v.empty()) return v;
            }
        }
    }
    const char *env = std::getenv("LANG");
    return (env && *env) ? std::string(env) : "zh_CN.UTF-8";
}

void emit_locale_feedback(AppState *state, bool ok, const std::string &msg, bool need_auth = false) {
    append_app_log(std::string("[LocaleTime] ") + (ok ? "" : "[ERR] ") + msg);
    std::ostringstream js;
    js << "window.__spinelLocaleTimeFeedback && window.__spinelLocaleTimeFeedback("
       << (ok ? "true" : "false") << ",\"" << json_escape(msg) << "\","
       << (need_auth ? "true" : "false") << ");";
    sys_internal::post_js_to_main(state, js.str(), false);
}

bool parse_bool_token(const std::string &v, bool default_val = false) {
    std::string t = trim_copy(v);
    for (char &c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t == "1" || t == "true" || t == "yes" || t == "on") return true;
    if (t == "0" || t == "false" || t == "no" || t == "off") return false;
    return default_val;
}

constexpr const char *kNtpDropinPath = "/etc/systemd/timesyncd.conf.d/50-spinelos-ntp.conf";
constexpr const char *kNtpMainConfPath = "/etc/systemd/timesyncd.conf";
constexpr const char *kFallbackNtpLine =
    "ntp1.aliyun.com time1.cloud.tencent.com ntp.neu.edu.cn 203.107.6.88 0.arch.pool.ntp.org";

struct NtpPreset {
    const char *host;
    const char *label;
    const char *region;
};

const std::vector<NtpPreset> &get_ntp_presets() {
    static const std::vector<NtpPreset> kPresets = {
        {"ntp.aliyun.com", "阿里云 NTP", "国内"},
        {"ntp.tencent.com", "腾讯云 NTP", "国内"},
        {"time.edu.cn", "中国教育网", "国内"},
        {"ntp.neu.edu.cn", "东北大学 NTP", "国内"},
        {"203.107.6.88", "阿里云直连 IP（绕过代理 DNS）", "国内直连"},
        {"cn.ntp.org.cn", "中国 NTP 池", "国内"},
        {"ntp.ntsc.ac.cn", "国家授时中心", "国内"},
        {"ntp.tuna.tsinghua.edu.cn", "清华 TUNA", "国内"},
        {"0.arch.pool.ntp.org", "Arch 官方池", "国际"}
    };
    return kPresets;
}

std::vector<std::string> default_ntp_servers() {
    return {"ntp.aliyun.com", "ntp.tencent.com", "time.edu.cn", "203.107.6.88"};
}

std::vector<std::string> split_ntp_tokens(const std::string &raw) {
    std::vector<std::string> tokens;
    std::string cur;
    for (unsigned char c : raw) {
        if (c == ',' || c == ';' || std::isspace(c)) {
            if (!cur.empty()) {
                tokens.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(static_cast<char>(c));
        }
    }
    if (!cur.empty()) tokens.push_back(std::move(cur));
    return tokens;
}

std::vector<std::string> read_configured_ntp_servers() {
    for (const char *path : {kNtpDropinPath, kNtpMainConfPath}) {
        std::ifstream ifs(path);
        if (!ifs.is_open()) continue;
        std::ostringstream ss;
        ss << ifs.rdbuf();
        auto parsed = parse_timesyncd_ntp_servers(ss.str());
        if (!parsed.empty()) return parsed;
    }
    return default_ntp_servers();
}

TimesyncStatusInfo query_timesync_status() {
    std::string out;
    int rc = 1;
    if (run_argv_capture({"timedatectl", "timesync-status"}, out, rc) && rc == 0) {
        return parse_timesync_status_output(out);
    }
    return {};
}

bool query_ntp_synchronized() {
    std::string out;
    int rc = 1;
    if (run_argv_capture({"timedatectl", "show", "--property=NTPSynchronized"}, out, rc) && rc == 0) {
        for (const auto &line : split_lines(out)) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            if (trim_copy(line.substr(0, eq)) == "NTPSynchronized") {
                return parse_bool_token(line.substr(eq + 1), false);
            }
        }
    }
    return false;
}

bool poll_ntp_sync_after_restart(int max_attempts = 5) {
    for (int i = 0; i < max_attempts; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (query_ntp_synchronized()) return true;
    }
    return false;
}

std::string build_ntp_unsynced_hint(const TimesyncStatusInfo &ts) {
    if (ts.server.find("198.18.") != std::string::npos) {
        return "（检测到当前服务器解析为代理 Fake-IP " + ts.server +
               "，请改选国内服务器或勾选直连 IP 203.107.6.88，或在代理软件中对 NTP/UDP 123 直连）";
    }
    if (!ts.server.empty()) {
        return "（当前正在尝试 " + ts.server + "，若长时间未同步请切换国内直连 IP 203.107.6.88 或检查 UDP 123 网络）";
    }
    return "（正在等待时间服务器响应，若开启代理可优先勾选直连 IP 203.107.6.88）";
}

struct TempFileGuard {
    std::string path;
    ~TempFileGuard() {
        if (!path.empty()) ::unlink(path.c_str());
    }
};

}  // namespace

bool is_valid_timezone_name(const std::string &tz) {
    if (tz.empty() || tz.size() > 64) return false;
    if (tz.front() == '/' || tz.back() == '/') return false;
    if (tz.find("..") != std::string::npos || tz.find("//") != std::string::npos) return false;
    for (unsigned char c : tz) {
        if (!std::isalnum(c) && c != '/' && c != '_' && c != '+' && c != '-') return false;
    }
    return true;
}

bool is_valid_locale_name(const std::string &loc) {
    if (loc.size() < 2 || loc.size() > 40) return false;
    if (loc.front() == '-' || loc.front() == '.') return false;
    bool has_alpha = false;
    for (unsigned char c : loc) {
        if (std::isalpha(c)) has_alpha = true;
        if (!std::isalnum(c) && c != '_' && c != '.' && c != '-') return false;
    }
    return has_alpha;
}

bool is_valid_datetime_string(const std::string &dt) {
    if (dt.size() != 19) return false;
    for (size_t i = 0; i < 19; ++i) {
        if (i == 4 || i == 7) {
            if (dt[i] != '-') return false;
        } else if (i == 10) {
            if (dt[i] != ' ') return false;
        } else if (i == 13 || i == 16) {
            if (dt[i] != ':') return false;
        } else if (!std::isdigit(static_cast<unsigned char>(dt[i]))) {
            return false;
        }
    }
    int year = std::atoi(dt.substr(0, 4).c_str());
    int mon = std::atoi(dt.substr(5, 2).c_str());
    int day = std::atoi(dt.substr(8, 2).c_str());
    int hour = std::atoi(dt.substr(11, 2).c_str());
    int min = std::atoi(dt.substr(14, 2).c_str());
    int sec = std::atoi(dt.substr(17, 2).c_str());
    return year >= 2000 && year <= 2099 &&
           mon >= 1 && mon <= 12 &&
           day >= 1 && day <= 31 &&
           hour >= 0 && hour <= 23 &&
           min >= 0 && min <= 59 &&
           sec >= 0 && sec <= 59;
}

bool is_valid_ntp_server(const std::string &host) {
    if (host.empty() || host.size() > 253) return false;
    if (host.front() == '.' || host.back() == '.' ||
        host.front() == '-' || host.back() == '-') {
        return false;
    }
    if (host.find("..") != std::string::npos) return false;
    for (unsigned char c : host) {
        if (!std::isalnum(c) && c != '.' && c != ':' && c != '-') return false;
    }
    if (is_valid_ipv4_addr(host)) return true;
    if (host.find(':') != std::string::npos) {
        struct in6_addr addr6{};
        return inet_pton(AF_INET6, host.c_str(), &addr6) == 1;
    }
    bool has_alpha = false;
    size_t start = 0;
    while (start <= host.size()) {
        size_t dot = host.find('.', start);
        size_t end = (dot == std::string::npos) ? host.size() : dot;
        size_t len = end - start;
        if (len == 0 || len > 63) return false;
        if (host[start] == '-' || host[end - 1] == '-') return false;
        for (size_t i = start; i < end; ++i) {
            if (std::isalpha(static_cast<unsigned char>(host[i]))) has_alpha = true;
        }
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return has_alpha;
}

std::vector<std::string> parse_timesyncd_ntp_servers(const std::string &conf_text) {
    std::vector<std::string> result;
    bool in_time = false;
    for (const auto &raw_line : split_lines(conf_text)) {
        std::string line = trim_copy(raw_line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            in_time = (line == "[Time]");
            continue;
        }
        if (!in_time) continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (trim_copy(line.substr(0, eq)) != "NTP") continue;

        std::vector<std::string> current;
        std::set<std::string> seen;
        std::istringstream iss(line.substr(eq + 1));
        std::string tok;
        while (iss >> tok) {
            if (is_valid_ntp_server(tok) && seen.insert(tok).second) {
                current.push_back(std::move(tok));
            }
        }
        result = std::move(current);
    }
    return result;
}

std::string format_timesyncd_dropin(const std::vector<std::string> &servers) {
    std::vector<std::string> clean;
    std::set<std::string> seen;
    for (const auto &raw : servers) {
        std::string s = trim_copy(raw);
        if (is_valid_ntp_server(s) && seen.insert(s).second) {
            clean.push_back(std::move(s));
        }
    }
    if (clean.empty()) {
        clean = default_ntp_servers();
    }
    std::ostringstream out;
    out << "# Managed by SpinelOS Settings (Locale & Time)\n"
        << "[Time]\n"
        << "NTP=";
    for (size_t i = 0; i < clean.size(); ++i) {
        if (i > 0) out << ' ';
        out << clean[i];
    }
    out << "\nFallbackNTP=" << kFallbackNtpLine << "\n";
    return out.str();
}

TimesyncStatusInfo parse_timesync_status_output(const std::string &output) {
    TimesyncStatusInfo info;
    for (const auto &raw_line : split_lines(output)) {
        std::string line = trim_copy(raw_line);
        if (line.rfind("Server:", 0) == 0) {
            info.server = trim_copy(line.substr(7));
            info.has_status = true;
        } else if (line.rfind("Packet count:", 0) == 0) {
            info.packet_count = std::atoi(trim_copy(line.substr(13)).c_str());
        }
    }
    return info;
}

ClockFormatConfig load_clock_format_config() {
    ClockFormatConfig cfg;
    fs::path p = sys_internal::config_dir() / "clock.conf";
    std::ifstream ifs(p);
    if (!ifs.is_open()) return cfg;
    std::string line;
    while (std::getline(ifs, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "use_24h") cfg.use_24h = parse_bool_token(v, true);
        else if (k == "show_seconds") cfg.show_seconds = parse_bool_token(v, false);
    }
    return cfg;
}

bool save_clock_format_config(const ClockFormatConfig &cfg) {
    std::error_code ec;
    fs::create_directories(sys_internal::config_dir(), ec);
    fs::path p = sys_internal::config_dir() / "clock.conf";
    std::ofstream ofs(p, std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << "use_24h=" << (cfg.use_24h ? "1" : "0") << "\n"
        << "show_seconds=" << (cfg.show_seconds ? "1" : "0") << "\n";
    return ofs.good();
}

void push_locale_time_state(AppState *state) {
    if (!state || !state->settings_view) return;
    launch_async_task("locale:get", [state]() {
        std::string timezone = "Asia/Shanghai";
        bool ntp = true;
        bool ntp_sync = false;
        bool local_rtc = false;
        bool can_ntp = true;

        std::string td_out;
        int td_rc = 1;
        if (run_argv_capture({"timedatectl", "show", "--property=Timezone", "--property=NTP",
                              "--property=NTPSynchronized", "--property=LocalRTC", "--property=CanNTP"},
                             td_out, td_rc) && td_rc == 0) {
            for (const auto &line : split_lines(td_out)) {
                auto eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string k = trim_copy(line.substr(0, eq));
                std::string v = trim_copy(line.substr(eq + 1));
                if (k == "Timezone" && !v.empty()) timezone = v;
                else if (k == "NTP") ntp = parse_bool_token(v, true);
                else if (k == "NTPSynchronized") ntp_sync = parse_bool_token(v, false);
                else if (k == "LocalRTC") local_rtc = parse_bool_token(v, false);
                else if (k == "CanNTP") can_ntp = parse_bool_token(v, true);
            }
        }

        const auto &zones = get_cached_timezones();
        std::string current_locale = read_configured_locale();
        std::vector<std::string> installed = read_installed_locales();
        std::set<std::string> installed_norm;
        for (const auto &item : installed) installed_norm.insert(normalize_locale_key(item));

        struct LocaleOption {
            std::string code;
            std::string label;
        };
        std::vector<LocaleOption> options = {
            {"zh_CN.UTF-8", "简体中文（中国） - zh_CN.UTF-8"},
            {"zh_TW.UTF-8", "繁體中文（台灣） - zh_TW.UTF-8"},
            {"zh_HK.UTF-8", "繁體中文（香港） - zh_HK.UTF-8"},
            {"en_US.UTF-8", "English (United States) - en_US.UTF-8"},
            {"en_GB.UTF-8", "English (United Kingdom) - en_GB.UTF-8"},
            {"ja_JP.UTF-8", "日本語 - ja_JP.UTF-8"},
            {"ko_KR.UTF-8", "한국어 - ko_KR.UTF-8"}
        };
        bool cur_in_list = false;
        for (const auto &opt : options) {
            if (normalize_locale_key(opt.code) == normalize_locale_key(current_locale)) {
                cur_in_list = true;
                break;
            }
        }
        if (!cur_in_list && !current_locale.empty()) {
            options.insert(options.begin(), {current_locale, current_locale + "（当前系统配置）"});
        }

        tzset();
        auto now_sys = std::chrono::system_clock::now();
        std::time_t now_t = std::chrono::system_clock::to_time_t(now_sys);
        long long epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_sys.time_since_epoch()).count();
        std::tm tm_local{};
        localtime_r(&now_t, &tm_local);
        char dt_buf[32]{};
        std::strftime(dt_buf, sizeof(dt_buf), "%Y-%m-%d %H:%M:%S", &tm_local);

        ClockFormatConfig clock_cfg = load_clock_format_config();
        bool sudo_nopass = check_sudo_nopass();
        std::vector<std::string> ntp_servers = read_configured_ntp_servers();
        TimesyncStatusInfo ts_status = query_timesync_status();
        const auto &ntp_presets = get_ntp_presets();

        std::ostringstream js;
        js << "window.__spinelLocaleTimeState && window.__spinelLocaleTimeState({"
           << "\"timezone\":\"" << json_escape(timezone) << "\","
           << "\"ntp\":" << (ntp ? "true" : "false") << ","
           << "\"ntp_sync\":" << (ntp_sync ? "true" : "false") << ","
           << "\"can_ntp\":" << (can_ntp ? "true" : "false") << ","
           << "\"ntp_server_active\":\"" << json_escape(ts_status.server) << "\","
           << "\"ntp_packet_count\":" << ts_status.packet_count << ","
           << "\"ntp_servers\":[";
        for (size_t i = 0; i < ntp_servers.size(); ++i) {
            if (i > 0) js << ",";
            js << "\"" << json_escape(ntp_servers[i]) << "\"";
        }
        js << "],\"ntp_presets\":[";
        for (size_t i = 0; i < ntp_presets.size(); ++i) {
            if (i > 0) js << ",";
            js << "{\"host\":\"" << json_escape(ntp_presets[i].host) << "\","
               << "\"label\":\"" << json_escape(ntp_presets[i].label) << "\","
               << "\"region\":\"" << json_escape(ntp_presets[i].region) << "\"}";
        }
        js << "],"
           << "\"local_rtc\":" << (local_rtc ? "true" : "false") << ","
           << "\"locale\":\"" << json_escape(current_locale) << "\","
           << "\"local_datetime\":\"" << dt_buf << "\","
           << "\"epoch_ms\":" << epoch_ms << ","
           << "\"use_24h\":" << (clock_cfg.use_24h ? "true" : "false") << ","
           << "\"show_seconds\":" << (clock_cfg.show_seconds ? "true" : "false") << ","
           << "\"sudo_nopass\":" << (sudo_nopass ? "true" : "false") << ","
           << "\"timezones\":[";
        for (size_t i = 0; i < zones.size(); ++i) {
            if (i > 0) js << ",";
            js << "\"" << json_escape(zones[i]) << "\"";
        }
        js << "],\"locales\":[";
        for (size_t i = 0; i < options.size(); ++i) {
            if (i > 0) js << ",";
            bool inst = installed_norm.count(normalize_locale_key(options[i].code)) > 0;
            js << "{\"code\":\"" << json_escape(options[i].code) << "\","
               << "\"label\":\"" << json_escape(options[i].label) << "\","
               << "\"installed\":" << (inst ? "true" : "false") << "}";
        }
        js << "]});";
        sys_internal::post_js_to_main(state, js.str(), false);
    });
}

void set_system_timezone(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    std::string tz = trim_copy(kv.count("timezone") ? kv["timezone"] : payload);
    std::string password = kv.count("password") ? kv["password"] : "";
    if (!is_valid_timezone_name(tz)) {
        emit_locale_feedback(state, false, "无效的时区名称，请选择有效的 IANA 时区。");
        return;
    }
    launch_async_task("locale:set-tz", [state, tz, password]() {
        std::string out;
        int rc = 1;
        bool need_auth = false;
        bool ok = run_privileged_argv({"timedatectl", "set-timezone", tz}, password, out, rc, need_auth);
        if (ok) {
            tzset();
            native_shell_sync_clock(state);
            emit_locale_feedback(state, true, "已将系统时区切换为 " + tz + "，顶栏时钟已同步更新。");
        } else {
            emit_locale_feedback(state, false, out.empty() ? "设置系统时区失败。" : trim_copy(out), need_auth);
        }
        push_locale_time_state(state);
    });
}

void set_system_ntp(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    bool enabled = parse_bool_token(kv.count("enabled") ? kv["enabled"] : payload, true);
    std::string password = kv.count("password") ? kv["password"] : "";
    launch_async_task("locale:set-ntp", [state, enabled, password]() {
        std::string out;
        int rc = 1;
        bool need_auth = false;
        bool ok = run_privileged_argv({"timedatectl", "set-ntp", enabled ? "true" : "false"},
                                      password, out, rc, need_auth);
        if (ok) {
            emit_locale_feedback(state, true, enabled ? "已开启网络自动校时 (NTP)。" : "已关闭网络自动校时，可手动设定日期时间。");
        } else {
            emit_locale_feedback(state, false, out.empty() ? "切换 NTP 自动校时失败。" : trim_copy(out), need_auth);
        }
        push_locale_time_state(state);
    });
}

void set_system_ntp_servers(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    std::string raw_servers = kv.count("servers") ? kv["servers"] : "";
    std::string password = kv.count("password") ? kv["password"] : "";

    std::vector<std::string> servers;
    std::set<std::string> seen;
    for (const auto &tok : split_ntp_tokens(raw_servers)) {
        if (!is_valid_ntp_server(tok)) {
            emit_locale_feedback(state, false, "无效的 NTP 服务器地址：" + tok + "（请填写合法域名或 IPv4/IPv6 地址）。");
            return;
        }
        if (seen.insert(tok).second) {
            servers.push_back(tok);
        }
    }
    if (servers.empty()) {
        emit_locale_feedback(state, false, "请至少选择或输入一个 NTP 时间同步服务器。");
        return;
    }
    if (servers.size() > 12) {
        emit_locale_feedback(state, false, "最多支持同时配置 12 个时间同步服务器。");
        return;
    }

    launch_async_task("locale:set-ntp-servers", [state, servers, password]() {
        char tmpl[] = "/tmp/spinel-ntp-XXXXXX";
        int fd = ::mkstemp(tmpl);
        if (fd < 0) {
            emit_locale_feedback(state, false, "创建临时 NTP 配置文件失败。");
            return;
        }
        TempFileGuard guard{tmpl};
        std::string conf = format_timesyncd_dropin(servers);
        size_t written = 0;
        while (written < conf.size()) {
            ssize_t n = ::write(fd, conf.data() + written, conf.size() - written);
            if (n <= 0) break;
            written += static_cast<size_t>(n);
        }
        ::close(fd);
        if (written != conf.size()) {
            emit_locale_feedback(state, false, "写入临时 NTP 配置文件失败。");
            return;
        }

        std::string out;
        int rc = 1;
        bool need_auth = false;
        static constexpr const char *kApplyNtpScript =
            "install -Dm644 \"$1\" /etc/systemd/timesyncd.conf.d/50-spinelos-ntp.conf && "
            "timedatectl set-ntp true && "
            "systemctl restart systemd-timesyncd.service";
        bool ok = run_privileged_argv({"sh", "-c", kApplyNtpScript, "_", guard.path},
                                      password, out, rc, need_auth);
        if (!ok) {
            emit_locale_feedback(state, false,
                                 out.empty() ? "保存 NTP 服务器配置失败。" : trim_copy(out),
                                 need_auth);
            push_locale_time_state(state);
            return;
        }

        bool synced = poll_ntp_sync_after_restart(5);
        native_shell_sync_clock(state);
        TimesyncStatusInfo ts = query_timesync_status();
        if (synced) {
            std::string msg = "已保存时间服务器并完成校时";
            if (!ts.server.empty()) msg += "（当前源：" + ts.server + "）";
            msg += "。";
            emit_locale_feedback(state, true, msg);
        } else {
            emit_locale_feedback(state, true,
                                 "已保存 " + std::to_string(servers.size()) +
                                     " 个时间服务器并重启校时服务，暂未完成同步" +
                                     build_ntp_unsynced_hint(ts));
        }
        push_locale_time_state(state);
    });
}

void sync_system_ntp_now(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    std::string password = kv.count("password") ? kv["password"] : "";
    launch_async_task("locale:sync-ntp", [state, password]() {
        std::string out;
        int rc = 1;
        bool need_auth = false;
        static constexpr const char *kRestartNtpScript =
            "timedatectl set-ntp true && systemctl restart systemd-timesyncd.service";
        bool ok = run_privileged_argv({"sh", "-c", kRestartNtpScript},
                                      password, out, rc, need_auth);
        if (!ok) {
            emit_locale_feedback(state, false,
                                 out.empty() ? "触发立即校时失败。" : trim_copy(out),
                                 need_auth);
            push_locale_time_state(state);
            return;
        }

        bool synced = poll_ntp_sync_after_restart(6);
        native_shell_sync_clock(state);
        TimesyncStatusInfo ts = query_timesync_status();
        if (synced) {
            std::string msg = "时间同步成功，顶栏时钟已更新";
            if (!ts.server.empty()) msg += "（当前源：" + ts.server + "）";
            msg += "。";
            emit_locale_feedback(state, true, msg);
        } else {
            emit_locale_feedback(state, false,
                                 "已重启校时服务，但暂未收到服务器响应" +
                                     build_ntp_unsynced_hint(ts));
        }
        push_locale_time_state(state);
    });
}

void set_system_datetime(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    std::string dt = trim_copy(kv.count("datetime") ? kv["datetime"] : "");
    std::string password = kv.count("password") ? kv["password"] : "";
    if (!is_valid_datetime_string(dt)) {
        emit_locale_feedback(state, false, "日期时间格式无效，请使用 YYYY-MM-DD HH:MM:SS。");
        return;
    }
    launch_async_task("locale:set-time", [state, dt, password]() {
        std::string out;
        int rc = 1;
        bool need_auth = false;
        // Disable NTP first if active so manual time change is accepted by timedated.
        run_privileged_argv({"timedatectl", "set-ntp", "false"}, password, out, rc, need_auth);
        if (need_auth) {
            emit_locale_feedback(state, false, out, true);
            push_locale_time_state(state);
            return;
        }
        out.clear();
        bool ok = run_privileged_argv({"timedatectl", "set-time", dt}, password, out, rc, need_auth);
        if (ok) {
            native_shell_sync_clock(state);
            emit_locale_feedback(state, true, "系统时间已手动设定为 " + dt + "。");
        } else {
            emit_locale_feedback(state, false, out.empty() ? "设置系统时间失败。" : trim_copy(out), need_auth);
        }
        push_locale_time_state(state);
    });
}

void set_system_local_rtc(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    bool local_rtc = parse_bool_token(kv.count("enabled") ? kv["enabled"] : payload, false);
    std::string password = kv.count("password") ? kv["password"] : "";
    launch_async_task("locale:set-rtc", [state, local_rtc, password]() {
        std::string out;
        int rc = 1;
        bool need_auth = false;
        bool ok = run_privileged_argv({"timedatectl", "set-local-rtc", local_rtc ? "1" : "0", "--adjust-system-clock"},
                                      password, out, rc, need_auth);
        if (ok) {
            native_shell_sync_clock(state);
            emit_locale_feedback(state, true,
                                 local_rtc ? "已启用硬件时钟本地时间（兼容 Windows 双系统）。"
                                           : "已恢复硬件时钟使用 UTC 标准时间（推荐）。");
        } else {
            emit_locale_feedback(state, false, out.empty() ? "更新硬件时钟模式失败。" : trim_copy(out), need_auth);
        }
        push_locale_time_state(state);
    });
}

void set_system_locale(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    std::string loc = trim_copy(kv.count("locale") ? kv["locale"] : "");
    std::string password = kv.count("password") ? kv["password"] : "";
    if (!is_valid_locale_name(loc)) {
        emit_locale_feedback(state, false, "无效的系统语言代码。");
        return;
    }
    launch_async_task("locale:set-lang", [state, loc, password]() {
        bool already_installed = false;
        std::string target_norm = normalize_locale_key(loc);
        for (const auto &inst : read_installed_locales()) {
            if (normalize_locale_key(inst) == target_norm) {
                already_installed = true;
                break;
            }
        }
        std::string out;
        int rc = 1;
        bool need_auth = false;
        bool ok = false;
        if (already_installed) {
            ok = run_privileged_argv({"localectl", "set-locale", "LANG=" + loc}, password, out, rc, need_auth);
        } else {
            static constexpr const char *kEnableLocaleScript =
                "set -e; "
                "awk -v loc=\"$1\" '{"
                "  if ($0 ~ /^#[[:space:]]*/ && index($0, loc \" \") > 0) { sub(/^#[[:space:]]*/, \"\"); found=1 }"
                "  else if (index($0, loc \" \") == 1) { found=1 }"
                "  print"
                "} END { if (!found) print loc \" UTF-8\" }' /etc/locale.gen > /etc/locale.gen.tmp && "
                "mv /etc/locale.gen.tmp /etc/locale.gen && "
                "locale-gen && "
                "localectl set-locale \"LANG=$1\"";
            ok = run_privileged_argv({"sh", "-c", kEnableLocaleScript, "_", loc}, password, out, rc, need_auth);
        }
        if (ok) {
            emit_locale_feedback(state, true, "系统默认语言已设置为 " + loc + "（新打开的终端与应用将生效，完整界面切换建议重新登录）。");
        } else {
            emit_locale_feedback(state, false, out.empty() ? "设置系统语言失败。" : trim_copy(out), need_auth);
        }
        push_locale_time_state(state);
    });
}

void set_clock_format(AppState *state, const std::string &payload) {
    auto kv = parse_kv(payload);
    ClockFormatConfig cfg = load_clock_format_config();
    if (kv.count("use_24h")) cfg.use_24h = parse_bool_token(kv["use_24h"], cfg.use_24h);
    if (kv.count("show_seconds")) cfg.show_seconds = parse_bool_token(kv["show_seconds"], cfg.show_seconds);
    bool ok = save_clock_format_config(cfg);
    if (ok) {
        native_shell_sync_clock(state);
        emit_locale_feedback(state, true, "顶栏时钟显示格式已更新。");
    } else {
        emit_locale_feedback(state, false, "保存时钟配置失败。");
    }
    push_locale_time_state(state);
}
