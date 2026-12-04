#include "desktop_widgets_model.hpp"

#include "ai/json_util.hpp"
#include "common.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace spinel::widgets {

namespace {

std::string to_lower_ascii(const std::string &s) {
    std::string out = s;
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string sanitize_slug(const std::string &raw) {
    std::string out;
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '-' || c == '_') out.push_back(static_cast<char>(c));
        if (out.size() >= 40) break;
    }
    return out;
}

uint64_t fnv1a(const std::string &s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string make_stable_id(const std::string &prefix, const std::string &seed) {
    std::ostringstream oss;
    oss << "w-" << sanitize_slug(prefix) << "-" << std::hex << (fnv1a(seed) & 0xFFFFFFULL);
    return oss.str();
}

int parse_minutes_from_text(const std::string &raw) {
    std::string low = to_lower_ascii(raw);
    for (size_t i = 0; i < low.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(low[i]))) {
            size_t j = i;
            while (j < low.size() && std::isdigit(static_cast<unsigned char>(low[j]))) ++j;
            int val = std::atoi(low.substr(i, j - i).c_str());
            std::string tail = low.substr(j, std::min<size_t>(16, low.size() - j));
            if (val > 0 && val <= 180 &&
                (tail.find("分") != std::string::npos || tail.find("min") != std::string::npos ||
                 tail.rfind("m", 0) == 0 || tail.rfind(" m", 0) == 0)) {
                return val;
            }
            if (val > 0 && val <= 12 &&
                (tail.find("小时") != std::string::npos || tail.find("hour") != std::string::npos ||
                 tail.rfind("h", 0) == 0)) {
                return val * 60;
            }
            i = j;
        }
    }
    return 25;
}

}  // namespace

std::string desktop_widgets_config_path() {
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    std::string base = (xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.config");
    return base + "/spinelos/widgets.json";
}

bool is_allowed_widget_kind(const std::string &kind) {
    return kind == "system_hud" || kind == "clock_countdown" || kind == "agent_radar" ||
           kind == "sticky_note" || kind == "command_watch" || kind == "drop_tool";
}

bool is_safe_widget_watch_command(const std::string &cmd, std::vector<std::string> &out_argv) {
    out_argv.clear();
    std::string t = trim_copy(cmd);
    if (t.empty() || t.size() > 160) return false;
    for (unsigned char c : t) {
        if (c < 0x20 || c == 0x7f || c == ';' || c == '&' || c == '|' ||
            c == '$' || c == '`' || c == '>' || c == '<' || c == '\\' ||
            c == '\'' || c == '"' || c == '(' || c == ')') {
            return false;
        }
    }
    std::istringstream iss(t);
    std::string tok;
    while (iss >> tok) {
        out_argv.push_back(tok);
        if (out_argv.size() > 8) return false;
    }
    if (out_argv.empty()) return false;

    for (size_t i = 1; i < out_argv.size(); ++i) {
        const std::string &a = out_argv[i];
        if (a == "--watch" || a == "--follow" || a.rfind("--watch=", 0) == 0 || a.rfind("--follow=", 0) == 0) {
            return false;
        }
    }

    const std::string &bin = out_argv[0];
    if (bin == "uptime" || bin == "sensors" || bin == "free" ||
        bin == "df" || bin == "uname" || bin == "lsblk") {
        return true;
    }
    if (bin == "nvidia-smi") {
        for (size_t i = 1; i < out_argv.size(); ++i) {
            const std::string &a = out_argv[i];
            if (a == "-l" || a == "--loop" || a == "--loop-ms" || a == "dmon" || a == "pmon" ||
                a.rfind("--loop=", 0) == 0 || a.rfind("--loop-ms=", 0) == 0 ||
                a.rfind("-l", 0) == 0) {
                return false;
            }
        }
        return true;
    }
    if (bin == "ip") {
        return out_argv.size() >= 2 &&
               (out_argv[1] == "a" || out_argv[1] == "addr" || out_argv[1] == "-br" || out_argv[1] == "-s");
    }
    if (bin == "ss") {
        return out_argv.size() >= 2 && out_argv[1].rfind("-", 0) == 0 && out_argv[1].find('K') == std::string::npos;
    }
    if (bin == "docker") {
        if (out_argv.size() < 2) return false;
        if (out_argv[1] == "ps") return true;
        if (out_argv[1] == "stats") {
            return std::find(out_argv.begin() + 2, out_argv.end(), "--no-stream") != out_argv.end();
        }
        return false;
    }
    if (bin == "journalctl") {
        if (out_argv.size() < 2 || out_argv.size() > 6) return false;
        for (size_t i = 1; i < out_argv.size(); ++i) {
            const std::string &a = out_argv[i];
            if (a == "-f" || (a.rfind("-", 0) == 0 && a.rfind("--", 0) != 0 && a.find('f') != std::string::npos)) {
                return false;
            }
        }
        return true;
    }
    if (bin == "ps") {
        return out_argv.size() <= 3;
    }
    return false;
}

std::vector<DesktopWidgetSpec> load_desktop_widgets(const std::string &path_override) {
    std::vector<DesktopWidgetSpec> out;
    std::string path = path_override.empty() ? desktop_widgets_config_path() : path_override;
    std::ifstream in(path);
    if (!in.is_open()) return out;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string raw = ss.str();
    if (raw.empty()) return out;

    spinel::ai::json_parse_array_str(raw, [&](const std::string &obj) {
        DesktopWidgetSpec spec;
        spinel::ai::json_parse_object_str(obj, [&](const std::string &k, const std::string &val, const std::string &) {
            if (k == "id") spec.id = sanitize_slug(val);
            else if (k == "kind") spec.kind = trim_copy(val);
            else if (k == "title") spec.title = val;
            else if (k == "subtitle") spec.subtitle = val;
            else if (k == "content") spec.content = val;
            else if (k == "command") spec.command = val;
            else if (k == "accent") spec.accent = trim_copy(val);
            else if (k == "duration_sec") spec.duration_sec = static_cast<int>(spinel::ai::json_scalar_i64(val, 1500));
            else if (k == "x") spec.x = static_cast<int>(spinel::ai::json_scalar_i64(val, -1));
            else if (k == "y") spec.y = static_cast<int>(spinel::ai::json_scalar_i64(val, -1));
            else if (k == "width") spec.width = std::clamp<int>(static_cast<int>(spinel::ai::json_scalar_i64(val, 264)), 210, 440);
        });
        if (!is_allowed_widget_kind(spec.kind)) return;
        if (spec.id.empty()) spec.id = make_stable_id(spec.kind, spec.title + "|" + spec.content);
        if (spec.duration_sec < 10 || spec.duration_sec > 86400) spec.duration_sec = 1500;
        if (spec.kind == "command_watch") {
            std::vector<std::string> argv;
            if (!is_safe_widget_watch_command(spec.command, argv)) return;
        }
        out.push_back(std::move(spec));
    });
    if (out.size() > 16) out.resize(16);
    return out;
}

bool save_desktop_widgets(const std::vector<DesktopWidgetSpec> &widgets, const std::string &path_override) {
    std::string path = path_override.empty() ? desktop_widgets_config_path() : path_override;
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);

    std::ostringstream oss;
    oss << "[\n";
    size_t count = std::min<size_t>(widgets.size(), 16);
    for (size_t i = 0; i < count; ++i) {
        const auto &w = widgets[i];
        if (i > 0) oss << ",\n";
        oss << "  {"
            << "\"id\":\"" << json_escape(w.id) << "\","
            << "\"kind\":\"" << json_escape(w.kind) << "\","
            << "\"title\":\"" << json_escape(w.title) << "\","
            << "\"subtitle\":\"" << json_escape(w.subtitle) << "\","
            << "\"content\":\"" << json_escape(w.content) << "\","
            << "\"command\":\"" << json_escape(w.command) << "\","
            << "\"duration_sec\":" << w.duration_sec << ","
            << "\"x\":" << w.x << ","
            << "\"y\":" << w.y << ","
            << "\"width\":" << std::clamp(w.width, 210, 440) << ","
            << "\"accent\":\"" << json_escape(w.accent) << "\""
            << "}";
    }
    oss << "\n]\n";
    return write_text_file(path, oss.str());
}

bool upsert_desktop_widget(const DesktopWidgetSpec &spec_in, const std::string &path_override) {
    DesktopWidgetSpec spec = spec_in;
    if (!is_allowed_widget_kind(spec.kind)) return false;
    if (spec.kind == "command_watch") {
        std::vector<std::string> argv;
        if (!is_safe_widget_watch_command(spec.command, argv)) return false;
    }
    if (spec.id.empty()) spec.id = make_stable_id(spec.kind, spec.title + "|" + spec.content);
    if (spec.accent.empty()) spec.accent = "#38bdf8";

    auto items = load_desktop_widgets(path_override);
    bool updated = false;
    for (auto &it : items) {
        if (it.id == spec.id) {
            if (spec.x < 0 && it.x >= 0) spec.x = it.x;
            if (spec.y < 0 && it.y >= 0) spec.y = it.y;
            it = spec;
            updated = true;
            break;
        }
    }
    if (!updated) {
        if (items.size() >= 12) items.erase(items.begin());
        items.push_back(std::move(spec));
    }
    return save_desktop_widgets(items, path_override);
}

bool remove_desktop_widget(const std::string &id, const std::string &path_override) {
    std::string target = sanitize_slug(id);
    if (target.empty()) return false;
    auto items = load_desktop_widgets(path_override);
    size_t before = items.size();
    std::erase_if(items, [&](const DesktopWidgetSpec &w) { return w.id == target; });
    if (items.size() == before) return false;
    return save_desktop_widgets(items, path_override);
}

bool clear_desktop_widgets(const std::string &path_override) {
    return save_desktop_widgets({}, path_override);
}

DesktopWidgetSpec make_preset_widget(const std::string &kind) {
    DesktopWidgetSpec w;
    w.kind = is_allowed_widget_kind(kind) ? kind : "system_hud";
    if (w.kind == "system_hud") {
        w.id = "w-preset-hud";
        w.title = "系统与显卡实时监视";
        w.subtitle = "CPU · RAM · GPU 温度";
        w.accent = "#38bdf8";
    } else if (w.kind == "clock_countdown") {
        w.id = "w-preset-timer";
        w.title = "番茄专注倒计时";
        w.subtitle = "当前时间与专注计时";
        w.duration_sec = 25 * 60;
        w.accent = "#a78bfa";
    } else if (w.kind == "agent_radar") {
        w.id = "w-preset-radar";
        w.title = "AI 后台任务雷达";
        w.subtitle = "Agent 会话与审批状态";
        w.accent = "#34d399";
    } else if (w.kind == "drop_tool") {
        w.id = "w-preset-webp";
        w.title = "图片转 WebP 投递盒";
        w.subtitle = "将 PNG / JPG 直接拖进卡片";
        w.content = "webp";
        w.accent = "#f59e0b";
    } else if (w.kind == "command_watch") {
        w.id = "w-preset-watch";
        w.title = "端口与系统巡检";
        w.subtitle = "df -hT";
        w.command = "df -hT";
        w.accent = "#22d3ee";
    } else {
        w.id = make_stable_id("note", "quick-note");
        w.title = "桌面便签";
        w.subtitle = "点击右上角 × 可融化移除";
        w.content = "• Alt+Space 输入「微件 ...」随时生成新组件";
        w.accent = "#60a5fa";
    }
    return w;
}

DesktopWidgetSpec forge_widget_from_natural_language(const std::string &prompt) {
    std::string raw = trim_copy(prompt);
    std::string low = to_lower_ascii(raw);
    DesktopWidgetSpec w;

    auto has_any = [&](std::initializer_list<const char *> keys) {
        for (const char *k : keys) {
            if (low.find(k) != std::string::npos) return true;
        }
        return false;
    };

    if (has_any({"webp", "压缩图片", "转图片", "格式转换", "投递盒", "拖进来", "drop"})) {
        w = make_preset_widget("drop_tool");
        w.id = make_stable_id("drop", raw);
        if (!raw.empty()) w.subtitle = raw;
        return w;
    }

    if (has_any({"倒计时", "番茄", "pomodoro", "timer", "countdown", "分钟", "时钟", "clock"})) {
        int mins = parse_minutes_from_text(raw);
        w.kind = "clock_countdown";
        w.id = make_stable_id("timer", raw);
        w.title = std::to_string(mins) + " 分钟专注倒计时";
        w.subtitle = raw.empty() ? "实时时钟与倒计时" : raw;
        w.duration_sec = mins * 60;
        w.accent = "#a78bfa";
        return w;
    }

    if (has_any({"gpu", "显卡", "显存", "cpu", "内存", "温度", "hud", "硬件", "性能监控"})) {
        w = make_preset_widget("system_hud");
        w.id = make_stable_id("hud", raw);
        if (!raw.empty()) w.subtitle = raw;
        return w;
    }

    if (has_any({"agent", "ai", "任务", "后台", "雷达", "待办", "todo"})) {
        w = make_preset_widget("agent_radar");
        w.id = make_stable_id("radar", raw);
        if (!raw.empty()) w.subtitle = raw;
        return w;
    }

    if (has_any({"nvidia-smi", "df", "free", "docker", "ss ", "端口", "传感器", "sensors", "ip "})) {
        w.kind = "command_watch";
        w.id = make_stable_id("watch", raw);
        if (low.find("nvidia-smi") != std::string::npos) {
            w.title = "NVIDIA GPU 实时观测";
            w.command = "nvidia-smi --query-gpu=name,temperature.gpu,utilization.gpu,memory.used,memory.total --format=csv,noheader";
        } else if (low.find("docker") != std::string::npos) {
            w.title = "Docker 容器状态";
            w.command = "docker ps --format {{.Names}}:{{.Status}}";
        } else if (low.find("端口") != std::string::npos || low.find("ss") != std::string::npos) {
            w.title = "本机监听端口";
            w.command = "ss -tln";
        } else if (low.find("ip") != std::string::npos) {
            w.title = "网络接口地址";
            w.command = "ip -br a";
        } else if (low.find("free") != std::string::npos) {
            w.title = "内存用量";
            w.command = "free -h";
        } else if (low.find("sensors") != std::string::npos) {
            w.title = "硬件传感器";
            w.command = "sensors";
        } else {
            w.title = "磁盘空间观测";
            w.command = "df -hT";
        }
        std::vector<std::string> argv;
        if (!is_safe_widget_watch_command(w.command, argv)) {
            w.command = "df -hT";
        }
        w.subtitle = w.command;
        w.accent = "#22d3ee";
        return w;
    }

    w.kind = "sticky_note";
    w.id = make_stable_id("note", raw.empty() ? "note" : raw);
    w.title = "桌面瞬态便签";
    w.subtitle = "AI 桌面微件";
    w.content = raw.empty() ? "在这里记录待办或灵感" : raw;
    w.accent = "#60a5fa";
    return w;
}

}  // namespace spinel::widgets
