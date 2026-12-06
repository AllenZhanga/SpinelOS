#include "desktop_widgets_model.hpp"

#include "ai/json_util.hpp"
#include "common.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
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

int parse_chinese_small_num(const std::string &s) {
    static const struct {
        const char *tok;
        int val;
    } kTable[] = {
        {"六十", 60}, {"四十五", 45}, {"三十", 30}, {"二十五", 25}, {"二十", 20},
        {"十五", 15}, {"十二", 12}, {"十一", 11}, {"十", 10}, {"九", 9},
        {"八", 8}, {"七", 7}, {"六", 6}, {"五", 5}, {"四", 4},
        {"三", 3}, {"两", 2}, {"二", 2}, {"一", 1}
    };
    for (const auto &item : kTable) {
        if (s == item.tok) return item.val;
    }
    return 0;
}

int parse_duration_sec_from_text(const std::string &raw, bool &found_explicit) {
    found_explicit = false;
    std::string low = to_lower_ascii(raw);

    if (low.find("半小时") != std::string::npos || low.find("半个钟") != std::string::npos) {
        found_explicit = true;
        return 1800;
    }
    if (low.find("一刻钟") != std::string::npos) {
        found_explicit = true;
        return 900;
    }

    int total_sec = 0;
    for (size_t i = 0; i < low.size();) {
        if (std::isdigit(static_cast<unsigned char>(low[i]))) {
            size_t j = i;
            while (j < low.size() && std::isdigit(static_cast<unsigned char>(low[j]))) ++j;
            int val = std::atoi(low.substr(i, j - i).c_str());
            std::string tail = trim_copy(low.substr(j, std::min<size_t>(16, low.size() - j)));
            if (val > 0) {
                if (tail.rfind("小时", 0) == 0 || tail.rfind("时", 0) == 0 ||
                    tail.rfind("hour", 0) == 0 || tail.rfind("hr", 0) == 0 || tail.rfind("h", 0) == 0) {
                    total_sec += val * 3600;
                    found_explicit = true;
                } else if (tail.rfind("分钟", 0) == 0 || tail.rfind("分", 0) == 0 ||
                           tail.rfind("min", 0) == 0 || tail.rfind("m", 0) == 0) {
                    total_sec += val * 60;
                    found_explicit = true;
                } else if (tail.rfind("秒", 0) == 0 || tail.rfind("sec", 0) == 0 || tail.rfind("s", 0) == 0) {
                    total_sec += val;
                    found_explicit = true;
                }
            }
            i = j;
            continue;
        }
        ++i;
    }

    if (!found_explicit) {
        static const char *const kCnNums[] = {
            "六十", "四十五", "三十", "二十五", "二十", "十五", "十二", "十一",
            "十", "九", "八", "七", "六", "五", "四", "三", "两", "二", "一"
        };
        for (const char *num_tok : kCnNums) {
            size_t pos = low.find(num_tok);
            if (pos == std::string::npos) continue;
            int nval = parse_chinese_small_num(num_tok);
            if (nval <= 0) continue;
            std::string after = trim_copy(low.substr(pos + std::strlen(num_tok), 12));
            if (after.rfind("小时", 0) == 0 || after.rfind("个小时", 0) == 0) {
                total_sec = nval * 3600;
                found_explicit = true;
                break;
            }
            if (after.rfind("分钟", 0) == 0 || after.rfind("分", 0) == 0) {
                total_sec = nval * 60;
                found_explicit = true;
                break;
            }
            if (after.rfind("秒", 0) == 0) {
                total_sec = nval;
                found_explicit = true;
                break;
            }
        }
    }

    if (!found_explicit) return 1500;
    return std::clamp(total_sec, 10, 86400);
}

std::string format_duration_label(int sec) {
    if (sec < 60) return std::to_string(sec) + " 秒";
    if (sec % 3600 == 0) return std::to_string(sec / 3600) + " 小时";
    if (sec > 3600 && (sec % 60) == 0) {
        return std::to_string(sec / 3600) + " 小时 " + std::to_string((sec % 3600) / 60) + " 分钟";
    }
    if (sec % 60 == 0) return std::to_string(sec / 60) + " 分钟";
    return std::to_string(sec / 60) + " 分 " + std::to_string(sec % 60) + " 秒";
}

std::string strip_forge_boilerplate(const std::string &raw) {
    std::string cur = trim_copy(raw);
    static const char *const kLeadTokens[] = {
        "请帮我", "帮我", "给我", "请", "桌面微件", "桌面小组件", "微件", "小组件",
        "捏一个", "捏个", "做一个", "做个", "建一个", "建个", "加一个", "加个",
        "创建一个", "创建", "生成一个", "生成", "钉一个", "钉到桌面", "钉在桌面",
        "添加", "新增", "一个", "个", ":", "：", ",", "，", " "
    };
    bool changed = true;
    while (changed && !cur.empty()) {
        changed = false;
        for (const char *tok : kLeadTokens) {
            size_t len = std::strlen(tok);
            if (cur.rfind(tok, 0) == 0) {
                cur = trim_copy(cur.substr(len));
                changed = true;
                break;
            }
        }
    }
    return cur.empty() ? trim_copy(raw) : cur;
}

std::string build_checklist_content(const std::string &raw, const std::string &cleaned) {
    std::string body = cleaned;
    for (const char *sep : {"：", ":"}) {
        size_t p = body.find(sep);
        if (p != std::string::npos) {
            std::string after = trim_copy(body.substr(p + std::strlen(sep)));
            if (!after.empty()) {
                body = after;
                break;
            }
        }
    }
    // Strip leading checklist category words if still attached directly (e.g. "待办清单 买牛奶, 写周报")
    for (const char *kw : {"待办清单", "任务列表", "备忘清单", "购物清单", "清单", "checklist", "todo"}) {
        std::string low_b = to_lower_ascii(body);
        size_t kw_len = std::strlen(kw);
        if (low_b.rfind(kw, 0) == 0 && body.size() > kw_len) {
            body = trim_copy(body.substr(kw_len));
            break;
        }
    }

    // Replace UTF-8 separators ("、" "，" "；" "\r") and ASCII delimiters (",", ";") with '\n'
    std::string norm = body;
    for (const char *sep : {"、", "，", "；", "\r"}) {
        size_t pos = 0;
        size_t slen = std::strlen(sep);
        while ((pos = norm.find(sep, pos)) != std::string::npos) {
            norm.replace(pos, slen, "\n");
            pos += 1;
        }
    }
    for (char &ch : norm) {
        if (ch == ',' || ch == ';') ch = '\n';
    }

    std::vector<std::string> items;
    for (const auto &line : split_lines(norm)) {
        std::string item = trim_copy(line);
        if (item.empty()) continue;
        if (item.rfind("[ ] ", 0) == 0 || item.rfind("[x] ", 0) == 0 || item.rfind("[X] ", 0) == 0) {
            items.push_back(item);
        } else {
            items.push_back("[ ] " + item);
        }
        if (items.size() >= 8) break;
    }

    // If no list items were extracted (e.g. user only typed "待办清单"), seed helpful defaults
    std::string low_raw = to_lower_ascii(raw);
    if (items.empty() ||
        (items.size() == 1 && (to_lower_ascii(items[0]) == "[ ] " + to_lower_ascii(cleaned) ||
                               low_raw == to_lower_ascii(cleaned)))) {
        bool has_delim = (body.find('\n') != std::string::npos || norm.find('\n') != std::string::npos);
        if (!has_delim) {
            return "[ ] 整理今日优先级\n[ ] 检查系统与待办收件箱\n[ ] 保持专注节奏";
        }
    }

    std::ostringstream oss;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) oss << "\n";
        oss << items[i];
    }
    return oss.str();
}

bool is_safe_nmcli_args(const std::vector<std::string> &argv) {
    size_t idx = 1;
    while (idx < argv.size() && argv[idx].rfind("-", 0) == 0) {
        const std::string &flag = argv[idx];
        if (flag == "-t" || flag == "--terse" || flag == "-p" || flag == "--pretty") {
            ++idx;
        } else if (flag == "-f" || flag == "--fields") {
            if (idx + 1 >= argv.size()) return false;
            idx += 2;
        } else {
            return false;
        }
    }
    if (idx + 1 >= argv.size()) return false;
    const std::string &obj = argv[idx];
    const std::string &verb = argv[idx + 1];
    if (obj != "general" && obj != "device" && obj != "dev" && obj != "connection" && obj != "con") {
        return false;
    }
    if (verb != "status" && verb != "show") return false;
    if (idx + 2 < argv.size()) {
        if (idx + 3 == argv.size() && argv[idx + 2] == "--active") return true;
        return false;
    }
    return true;
}

bool is_safe_systemctl_args(const std::vector<std::string> &argv) {
    bool has_readonly_verb = false;
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string &a = argv[i];
        if (a == "--failed" || a == "list-units" || a == "is-active" || a == "is-failed") {
            has_readonly_verb = true;
            continue;
        }
        if (a == "--no-pager" || a == "--no-legend" || a == "--user" ||
            a.rfind("--state=", 0) == 0 || a.rfind("--type=", 0) == 0) {
            continue;
        }
        // Only allow a safe unit-name argument when querying is-active / is-failed
        if (has_readonly_verb && !a.empty() && a[0] != '-') {
            continue;
        }
        return false;
    }
    return has_readonly_verb;
}

}  // namespace

std::string desktop_widgets_config_path() {
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    std::string base = (xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.config");
    return base + "/spinelos/widgets.json";
}

bool is_allowed_widget_kind(const std::string &kind) {
    return kind == "system_hud" || kind == "live_clock" || kind == "clock_countdown" ||
           kind == "net_speed" || kind == "agent_radar" || kind == "checklist" ||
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
        bin == "df" || bin == "uname" || bin == "lsblk" ||
        bin == "date" || bin == "hostname" || bin == "nproc") {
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
               (out_argv[1] == "a" || out_argv[1] == "addr" ||
                out_argv[1] == "-br" || out_argv[1] == "-s" ||
                out_argv[1] == "r" || out_argv[1] == "route");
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
        return out_argv.size() <= 4;
    }
    if (bin == "nmcli") {
        return is_safe_nmcli_args(out_argv);
    }
    if (bin == "systemctl") {
        return is_safe_systemctl_args(out_argv);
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
    } else if (w.kind == "live_clock") {
        w.id = "w-preset-clock";
        w.title = "桌面数字时钟";
        w.subtitle = "实时时间与星期日历";
        w.accent = "#60a5fa";
    } else if (w.kind == "clock_countdown") {
        w.id = "w-preset-timer";
        w.title = "番茄专注倒计时";
        w.subtitle = "当前时间与专注计时";
        w.duration_sec = 25 * 60;
        w.accent = "#a78bfa";
    } else if (w.kind == "net_speed") {
        w.id = "w-preset-net";
        w.title = "实时网络吞吐";
        w.subtitle = "下载 / 上传实时速率";
        w.accent = "#22d3ee";
    } else if (w.kind == "agent_radar") {
        w.id = "w-preset-radar";
        w.title = "AI 后台任务雷达";
        w.subtitle = "Agent 会话与审批状态";
        w.accent = "#34d399";
    } else if (w.kind == "checklist") {
        w.id = "w-preset-checklist";
        w.title = "桌面待办清单";
        w.subtitle = "点击勾选实时保存进度";
        w.content = "[ ] 整理今日优先级\n[ ] 检查系统与待办收件箱\n[ ] 保持专注节奏";
        w.accent = "#818cf8";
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
    std::string cleaned = strip_forge_boilerplate(raw);
    std::string low = to_lower_ascii(raw);
    std::string low_clean = to_lower_ascii(cleaned);
    std::string low_compact;
    low_compact.reserve(low.size());
    for (char ch : low) {
        if (ch != ' ' && ch != '\t') low_compact.push_back(ch);
    }
    DesktopWidgetSpec w;

    auto has_any = [&](std::initializer_list<const char *> keys) {
        for (const char *k : keys) {
            if (low.find(k) != std::string::npos) return true;
        }
        return false;
    };
    auto has_any_compact = [&](std::initializer_list<const char *> keys) {
        for (const char *k : keys) {
            if (low_compact.find(k) != std::string::npos) return true;
        }
        return false;
    };

    // 1. Directly typed safe command (e.g. "uptime", "nmcli dev status", "df -hT")
    {
        std::vector<std::string> direct_argv;
        if (!cleaned.empty() && is_safe_widget_watch_command(cleaned, direct_argv)) {
            w.kind = "command_watch";
            w.id = make_stable_id("watch", cleaned);
            w.title = "命令实时巡检";
            w.subtitle = cleaned;
            w.command = cleaned;
            w.accent = "#22d3ee";
            return w;
        }
    }

    // 2. Multi-mode drop tools (sha256 / zip / png / jpg / webp)
    if (has_any({"sha256", "哈希", "校验", "md5"})) {
        w = make_preset_widget("drop_tool");
        w.id = make_stable_id("drop-sha", raw);
        w.title = "文件 SHA256 校验盒";
        w.subtitle = cleaned.empty() ? "拖入文件自动计算并复制 SHA256" : cleaned;
        w.content = "sha256";
        return w;
    }
    if (has_any({"zip", "打包", "归档", "压缩文件", "压缩包"})) {
        w = make_preset_widget("drop_tool");
        w.id = make_stable_id("drop-zip", raw);
        w.title = "文件快速打包盒";
        w.subtitle = cleaned.empty() ? "拖入文件/目录就地打包为 .zip" : cleaned;
        w.content = "zip";
        return w;
    }
    if (has_any_compact({"转png", "转成png", "png格式", "to_png"})) {
        w = make_preset_widget("drop_tool");
        w.id = make_stable_id("drop-png", raw);
        w.title = "图片转 PNG 投递盒";
        w.subtitle = cleaned.empty() ? "将 JPG / WebP / BMP 拖入转 PNG" : cleaned;
        w.content = "png";
        return w;
    }
    if (has_any_compact({"转jpg", "转jpeg", "转成jpg", "转成jpeg", "jpg格式", "to_jpg"})) {
        w = make_preset_widget("drop_tool");
        w.id = make_stable_id("drop-jpg", raw);
        w.title = "图片转 JPG 投递盒";
        w.subtitle = cleaned.empty() ? "将 PNG / WebP / BMP 拖入转 JPG" : cleaned;
        w.content = "jpg";
        return w;
    }
    if (has_any({"webp", "压缩图片", "转图片", "格式转换", "投递盒", "拖进来", "drop"})) {
        w = make_preset_widget("drop_tool");
        w.id = make_stable_id("drop", raw);
        if (!raw.empty()) w.subtitle = raw;
        return w;
    }

    // 3. Live network throughput monitor
    if (has_any({"网速", "流量", "带宽", "下载速度", "上传速度", "网络速率", "网络监控",
                 "netspeed", "net speed", "bandwidth", "network speed"})) {
        w = make_preset_widget("net_speed");
        w.id = make_stable_id("net", raw);
        if (!cleaned.empty()) w.subtitle = cleaned;
        return w;
    }

    // 4. Countdown timer vs live digital clock
    bool found_duration = false;
    int parsed_sec = parse_duration_sec_from_text(raw, found_duration);
    if (has_any({"倒计时", "番茄", "专注", "计时", "提醒", "pomodoro", "timer", "countdown"}) ||
        found_duration) {
        w.kind = "clock_countdown";
        w.id = make_stable_id("timer", raw);
        w.title = format_duration_label(parsed_sec) + "倒计时";
        w.subtitle = raw.empty() ? "实时时钟与倒计时" : raw;
        w.duration_sec = parsed_sec;
        w.accent = "#a78bfa";
        return w;
    }
    if (has_any({"时钟", "电子表", "时间", "日期", "日历", "几点", "clock", "calendar"}) &&
        !has_any({"开机时间", "运行时长"})) {
        w = make_preset_widget("live_clock");
        w.id = make_stable_id("clock", raw);
        if (!cleaned.empty()) w.subtitle = cleaned;
        return w;
    }

    // 5. Interactive desktop checklist (unless user clearly asked for AI/Agent radar)
    if (has_any({"清单", "待办", "todo", "checklist", "打卡", "备忘清单", "购物", "任务列表"}) &&
        !has_any({"agent", "ai", "雷达", "审批"})) {
        w = make_preset_widget("checklist");
        w.id = make_stable_id("list", raw);
        w.title = "桌面待办清单";
        w.content = build_checklist_content(raw, cleaned);
        w.subtitle = "点击勾选实时保存";
        return w;
    }

    // 6. Specific safe read-only command watchers (checked before generic system_hud)
    struct WatchIntent {
        std::initializer_list<const char *> keys;
        const char *title;
        const char *cmd;
    };
    static const WatchIntent kWatchIntents[] = {
        {{"nvidia-smi", "显卡详情", "gpu详情", "显存占用"},
         "NVIDIA GPU 实时观测",
         "nvidia-smi --query-gpu=name,temperature.gpu,utilization.gpu,memory.used,memory.total --format=csv,noheader"},
        {{"docker stats", "容器资源"},
         "Docker 容器资源",
         "docker stats --no-stream"},
        {{"docker", "容器"},
         "Docker 容器状态",
         "docker ps --format {{.Names}}:{{.Status}}"},
        {{"端口", "监听", "ss ", "ss-", "socket"},
         "本机监听端口",
         "ss -tln"},
        {{"路由", "route"},
         "系统路由表",
         "ip r"},
        {{"ip地址", "内网ip", "网卡", "网络地址", "ip ", "ip-"},
         "网络接口地址",
         "ip -br a"},
        {{"wifi", "无线", "网络状态", "nmcli"},
         "网络连接状态",
         "nmcli -t -f DEVICE,TYPE,STATE,CONNECTION dev status"},
        {{"磁盘", "硬盘", "存储", "空间", "容量", "df"},
         "磁盘空间观测",
         "df -hT"},
        {{"分区", "挂载", "块设备", "lsblk"},
         "磁盘分区与挂载",
         "lsblk -o NAME,SIZE,TYPE,MOUNTPOINT"},
        {{"内存排行", "最占内存"},
         "进程内存占用排行",
         "ps -eo pid,comm,%mem,%cpu --sort=-%mem"},
        {{"进程", "cpu排行", "最占cpu", "top", "ps "},
         "进程 CPU 占用排行",
         "ps -eo pid,comm,%cpu,%mem --sort=-%cpu"},
        {{"free", "swap", "交换分区", "内存详情"},
         "内存与 Swap 用量",
         "free -h"},
        {{"传感器", "风扇", "sensors"},
         "硬件传感器",
         "sensors"},
        {{"开机时间", "运行时长", "系统负载", "uptime"},
         "系统负载与运行时长",
         "uptime"},
        {{"日志", "报错", "journal"},
         "最近系统错误日志",
         "journalctl -p err -n 5 --no-pager"},
        {{"异常服务", "失败服务", "systemd"},
         "异常 Systemd 服务",
         "systemctl --failed --no-legend --no-pager"},
        {{"内核", "系统版本", "uname"},
         "系统内核版本",
         "uname -sr"},
    };
    for (const auto &wi : kWatchIntents) {
        if (has_any(wi.keys)) {
            w.kind = "command_watch";
            w.id = make_stable_id("watch", raw);
            w.title = wi.title;
            w.command = wi.cmd;
            std::vector<std::string> argv;
            if (!is_safe_widget_watch_command(w.command, argv)) {
                w.command = "df -hT";
            }
            w.subtitle = w.command;
            w.accent = "#22d3ee";
            return w;
        }
    }

    // 7. Generic hardware / performance HUD
    if (has_any({"gpu", "显卡", "显存", "cpu", "内存", "温度", "hud", "硬件",
                 "性能", "资源", "系统监控", "电脑状态", "状态监控"})) {
        w = make_preset_widget("system_hud");
        w.id = make_stable_id("hud", raw);
        if (!raw.empty()) w.subtitle = raw;
        return w;
    }

    // 8. AI Agent Radar
    if (has_any({"agent", "ai", "copilot", "codex", "任务", "后台", "雷达", "审批"})) {
        w = make_preset_widget("agent_radar");
        w.id = make_stable_id("radar", raw);
        if (!raw.empty()) w.subtitle = raw;
        return w;
    }

    // 9. Sticky note fallback (strip explicit "便签"/"记一下"/"备忘" prefixes if present)
    std::string note_body = raw;
    if (!cleaned.empty()) {
        for (const char *pfx : {"便签：", "便签:", "便签 ", "记一下：", "记一下:", "记一下 ", "备忘：", "备忘:", "备忘 "}) {
            if (cleaned.rfind(pfx, 0) == 0 && cleaned.size() > std::strlen(pfx)) {
                note_body = trim_copy(cleaned.substr(std::strlen(pfx)));
                break;
            }
        }
        if (note_body == raw && cleaned != raw) {
            note_body = cleaned;
        }
    }
    w.kind = "sticky_note";
    w.id = make_stable_id("note", raw.empty() ? "note" : raw);
    w.title = "桌面瞬态便签";
    w.subtitle = "AI 桌面微件";
    w.content = note_body.empty() ? "在这里记录待办或灵感" : note_body;
    w.accent = "#60a5fa";
    return w;
}

}  // namespace spinel::widgets
