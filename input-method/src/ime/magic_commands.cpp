#include "magic_commands.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace fs = std::filesystem;

namespace spinel::ime {

namespace {

constexpr std::size_t kMaxMagicBufferBytes = 192;

MagicAction make_consumed(std::string committed = {}) {
    MagicAction a;
    a.consumed = true;
    a.committed = std::move(committed);
    return a;
}

std::string trim_ws(const std::string &s) {
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string to_lower_ascii(const std::string &s) {
    std::string out = s;
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string truncate_utf8(const std::string &s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    std::size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n) + "…";
}

std::string collapse_single_line(const std::string &s) {
    std::string out;
    out.reserve(std::min<std::size_t>(s.size(), 96));
    bool prev_space = false;
    for (unsigned char c : s) {
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!prev_space && !out.empty()) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            prev_space = false;
        }
        if (out.size() >= 84) break;
    }
    return truncate_utf8(out, 64);
}

std::string unescape_tsv_field(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char nx = s[++i];
            if (nx == 'n') out += '\n';
            else if (nx == 'r') out += '\r';
            else if (nx == 't') out += '\t';
            else out += nx;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string default_clipboard_history_path() {
    if (const char *xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg) {
        return (fs::path(xdg) / "spinelos" / "clipboard_history.tsv").string();
    }
    if (const char *home = std::getenv("HOME"); home && *home) {
        return (fs::path(home) / ".local" / "state" / "spinelos" / "clipboard_history.tsv").string();
    }
    return {};
}

class CalcParser {
public:
    explicit CalcParser(const std::string &s) : s_(s) {}

    bool parse(double &out) {
        double v = 0.0;
        if (!parse_expr(v)) return false;
        skip_ws();
        if (pos_ != s_.size() || !std::isfinite(v)) return false;
        out = v;
        return true;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool parse_expr(double &out) {
        if (!parse_term(out)) return false;
        while (true) {
            skip_ws();
            if (pos_ >= s_.size()) break;
            char op = s_[pos_];
            if (op != '+' && op != '-') break;
            ++pos_;
            double rhs = 0.0;
            if (!parse_term(rhs)) return false;
            out = (op == '+') ? (out + rhs) : (out - rhs);
        }
        return true;
    }

    bool parse_term(double &out) {
        if (!parse_power(out)) return false;
        while (true) {
            skip_ws();
            if (pos_ >= s_.size()) break;
            char op = s_[pos_];
            if (op != '*' && op != '/' && op != '%') break;
            ++pos_;
            double rhs = 0.0;
            if (!parse_power(rhs)) return false;
            if (op == '*') out *= rhs;
            else if (op == '/') {
                if (std::fabs(rhs) < 1e-15) return false;
                out /= rhs;
            } else {
                if (std::fabs(rhs) < 1e-15) return false;
                out = std::fmod(out, rhs);
            }
        }
        return true;
    }

    bool parse_power(double &out) {
        if (!parse_unary(out)) return false;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '^') {
            ++pos_;
            double rhs = 0.0;
            if (!parse_power(rhs)) return false;
            out = std::pow(out, rhs);
        }
        return true;
    }

    bool parse_unary(double &out) {
        skip_ws();
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '+') {
            ++pos_;
            return parse_unary(out);
        }
        if (s_[pos_] == '-') {
            ++pos_;
            double v = 0.0;
            if (!parse_unary(v)) return false;
            out = -v;
            return true;
        }
        return parse_primary(out);
    }

    bool parse_primary(double &out) {
        skip_ws();
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '(') {
            ++pos_;
            if (!parse_expr(out)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ')') return false;
            ++pos_;
            return true;
        }
        const char *start = s_.c_str() + pos_;
        char *end = nullptr;
        double val = std::strtod(start, &end);
        if (end == start) return false;
        pos_ = static_cast<std::size_t>(end - s_.c_str());
        out = val;
        return true;
    }

    const std::string &s_;
    std::size_t pos_ = 0;
};

struct LocalCmdEntry {
    const char *keywords;
    const char *label;
    const char *cmd;
};

constexpr LocalCmdEntry kLocalCommands[] = {
    {"port 8080 listen tcp udp 端口 占用", "查看端口占用: ss -tulpn", "ss -tulpn"},
    {"port 8080 端口 进程", "查 8080 端口: ss -tulpn | grep 8080", "ss -tulpn | grep 8080"},
    {"disk space df storage 磁盘 空间", "查看磁盘空间: df -hT", "df -hT"},
    {"mem ram memory free 内存", "查看内存占用: free -h", "free -h"},
    {"gpu nvidia vram 显卡 显存 温度", "查看 NVIDIA 显卡: nvidia-smi", "nvidia-smi"},
    {"ip network addr eth wifi 网络 地址", "查看本机 IP: ip -br a", "ip -br a"},
    {"log journal error crash 日志 报错", "最近系统日志: journalctl -xe -n 50", "journalctl -xe -n 50"},
    {"ota update upgrade 更新 升级 系统", "SpinelOS 全量更新: sudo spinel-update --full -y", "sudo spinel-update --full -y"},
    {"ssh sshd remote 远程 维护", "启用 SSH 服务: sudo systemctl enable --now sshd", "sudo systemctl enable --now sshd"},
    {"autologin login greetd 自动登录 登录", "开启自动登录: sudo spinel-login-setup --autologin $USER", "sudo spinel-login-setup --autologin $USER"},
    {"docker ps container 容器", "查看运行容器: docker ps -a", "docker ps -a"},
    {"git status diff log 分支 提交", "查看 Git 状态: git status -sb", "git status -sb"},
    {"tar zip extract 解压 压缩", "解压归档: tar -xvf ", "tar -xvf "},
    {"find search file 查找 文件", "按名查找文件: find . -maxdepth 3 -iname '*'", "find . -maxdepth 3 -iname '*'"},
    {"kill pkill process 杀进程 进程", "查找进程: ps aux | grep -i ", "ps aux | grep -i "},
    {"reboot shutdown 重启 关机", "立即重启: sudo reboot", "sudo reboot"},
};

}  // namespace

bool evaluate_magic_calc(const std::string &expr, std::string &out_result) {
    std::string cleaned = trim_ws(expr);
    if (cleaned.empty() || cleaned.size() > 128) return false;
    double val = 0.0;
    CalcParser parser(cleaned);
    if (!parser.parse(val)) return false;

    std::ostringstream oss;
    double rounded = std::round(val);
    if (std::fabs(val - rounded) < 1e-9 && std::fabs(val) < 1e15) {
        oss << static_cast<long long>(rounded);
    } else {
        oss << std::fixed << std::setprecision(6) << val;
        std::string s = oss.str();
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
        out_result = s;
        return !out_result.empty();
    }
    out_result = oss.str();
    return !out_result.empty();
}

std::vector<MagicCandidate> search_magic_clipboard(const std::string &query,
                                                   const std::string &history_path_override) {
    std::vector<MagicCandidate> out;
    std::string path = history_path_override.empty() ? default_clipboard_history_path() : history_path_override;
    if (path.empty()) return out;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return out;

    std::string q = to_lower_ascii(trim_ws(query));
    std::vector<std::string> tokens;
    {
        std::istringstream iss(q);
        std::string tok;
        while (iss >> tok) tokens.push_back(tok);
    }

    std::string line;
    while (std::getline(ifs, line) && out.size() < 7) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string txt = unescape_tsv_field(line.substr(tab + 1));
        if (txt.empty()) continue;
        std::string lower = to_lower_ascii(txt);
        bool ok = true;
        for (const auto &tok : tokens) {
            if (lower.find(tok) == std::string::npos) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        out.push_back({"📋 " + collapse_single_line(txt), txt, "", false});
    }
    return out;
}

std::vector<MagicCandidate> search_magic_local_commands(const std::string &query) {
    std::vector<MagicCandidate> out;
    std::string q = to_lower_ascii(trim_ws(query));
    if (q.empty()) return out;

    for (std::size_t i = 0; i < q.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(q[i]))) {
            std::size_t j = i;
            while (j < q.size() && std::isdigit(static_cast<unsigned char>(q[j]))) ++j;
            if (j - i >= 2 && j - i <= 5) {
                std::string port = q.substr(i, j - i);
                int pnum = std::atoi(port.c_str());
                if (pnum >= 20 && pnum <= 65535 &&
                    (q.find("port") != std::string::npos || q.find("端口") != std::string::npos ||
                     q.find("占用") != std::string::npos || q.find("listen") != std::string::npos ||
                     q.size() == port.size())) {
                    std::string cmd = "ss -tulpn | grep :" + port;
                    out.push_back({"⌘ " + cmd, cmd, "", false});
                    break;
                }
            }
            i = j;
        }
    }

    std::vector<std::string> tokens;
    {
        std::istringstream iss(q);
        std::string tok;
        while (iss >> tok) tokens.push_back(tok);
    }

    for (const auto &e : kLocalCommands) {
        std::string hay = to_lower_ascii(std::string(e.keywords) + " " + e.cmd);
        bool matched = false;
        for (const auto &tok : tokens) {
            if (hay.find(tok) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (matched) {
            bool dup = false;
            for (const auto &existing : out) {
                if (existing.commit_text == e.cmd) { dup = true; break; }
            }
            if (!dup) out.push_back({std::string("⌘ ") + e.label, e.cmd, "", false});
            if (out.size() >= 5) break;
        }
    }
    return out;
}

MagicSession::MagicSession(std::size_t page_size) : page_size_(std::clamp<std::size_t>(page_size, 1, 9)) {}

void MagicSession::set_page_size(std::size_t page_size) {
    page_size_ = std::clamp<std::size_t>(page_size, 1, 9);
    ++revision_;
}

void MagicSession::clear() {
    if (!active_ && buffer_.empty() && candidates_.empty()) return;
    active_ = false;
    buffer_.clear();
    candidates_.clear();
    selected_ = 0;
    loading_ai_ = false;
    has_ai_results_ = false;
    ++generation_;
    ++revision_;
}

bool MagicSession::try_start(char first_char) {
    if (first_char != '/') return false;
    active_ = true;
    buffer_ = "/";
    selected_ = 0;
    loading_ai_ = false;
    has_ai_results_ = false;
    ++generation_;
    refresh_local();
    return true;
}

std::string MagicSession::preedit() const {
    if (!active_) return {};
    if (loading_ai_) return "✦ " + buffer_ + " (思考中…)";
    return "✦ " + buffer_;
}

std::vector<std::string> MagicSession::candidate_page_labels() const {
    std::vector<std::string> out;
    if (candidates_.empty()) return out;
    const std::size_t start = page() * page_size_;
    const std::size_t end = std::min(candidates_.size(), start + page_size_);
    out.reserve(end - start);
    for (std::size_t i = start; i < end; ++i) {
        out.push_back(candidates_[i].label);
    }
    return out;
}

bool MagicSession::parse_command(std::string &out_cmd, std::string &out_arg) const {
    out_cmd.clear();
    out_arg.clear();
    if (buffer_.empty() || buffer_[0] != '/') return false;
    std::size_t sp = buffer_.find(' ');
    if (sp == std::string::npos) {
        out_cmd = to_lower_ascii(buffer_.substr(1));
        return true;
    }
    out_cmd = to_lower_ascii(buffer_.substr(1, sp - 1));
    out_arg = trim_ws(buffer_.substr(sp + 1));
    return true;
}

bool MagicSession::allow_digit_shortcut() const {
    if (has_ai_results_) return true;
    std::string cmd, arg;
    parse_command(cmd, arg);
    if (cmd.empty() || cmd == "date" || cmd == "time" || cmd == "now") return true;
    if ((cmd == "s" || cmd == "clip") && arg.empty()) return true;
    return false;
}

void MagicSession::refresh_local() {
    candidates_.clear();
    selected_ = 0;
    loading_ai_ = false;
    has_ai_results_ = false;
    ++revision_;

    std::string cmd, arg;
    parse_command(cmd, arg);
    const bool has_space = buffer_.find(' ') != std::string::npos;

    if (!has_space && (cmd.empty() || (cmd != "date" && cmd != "time" && cmd != "now" && cmd != "s" && cmd != "clip"))) {
        struct MenuTemplate {
            const char *name;
            const char *label;
            const char *fill;
        };
        static constexpr MenuTemplate kMenus[] = {
            {"en",   "/en 翻译成英文 (Tab/Enter 触发 AI)", "/en "},
            {"zh",   "/zh 翻译成中文 (Tab/Enter 触发 AI)", "/zh "},
            {"cmd",  "/cmd 生成 Linux 命令",              "/cmd "},
            {"s",    "/s 检索历史剪贴板",                  "/s "},
            {"calc", "/calc 快速算式计算",                 "/calc "},
            {"date", "/date 插入当前日期时间",             "/date"},
            {"ai",   "/ai 灵感续写与改写",                 "/ai "},
        };
        for (const auto &m : kMenus) {
            std::string nm(m.name);
            if (cmd.empty() || nm.rfind(cmd, 0) == 0) {
                candidates_.push_back({m.label, "", m.fill, false});
            }
        }
        if (candidates_.empty()) {
            candidates_.push_back({buffer_ + " (按 Enter 直接输入)", buffer_, "", false});
        }
        return;
    }

    if (cmd == "date" || cmd == "time" || cmd == "now") {
        std::time_t now = std::time(nullptr);
        std::tm lt{};
        localtime_r(&now, &lt);
        char d1[32]{}, d2[64]{}, d3[32]{}, d4[64]{};
        std::strftime(d1, sizeof(d1), "%Y-%m-%d", &lt);
        std::strftime(d2, sizeof(d2), "%Y-%m-%d %H:%M", &lt);
        std::strftime(d3, sizeof(d3), "%H:%M:%S", &lt);
        std::strftime(d4, sizeof(d4), "%Y年%m月%d日", &lt);
        candidates_.push_back({d1, d1, "", false});
        candidates_.push_back({d2, d2, "", false});
        candidates_.push_back({d3, d3, "", false});
        candidates_.push_back({d4, d4, "", false});
        std::string ts = std::to_string(static_cast<long long>(now));
        candidates_.push_back({"Unix: " + ts, ts, "", false});
        return;
    }

    if (cmd == "calc") {
        std::string res;
        if (evaluate_magic_calc(arg, res)) {
            candidates_.push_back({"= " + res, res, "", false});
            candidates_.push_back({arg + " = " + res, arg + " = " + res, "", false});
        } else {
            candidates_.push_back({arg.empty() ? "输入算式，如 /calc (1920*1080)/4" : "算式未完成…", "", "", false});
        }
        return;
    }

    if (cmd == "s" || cmd == "clip") {
        candidates_ = search_magic_clipboard(arg, clipboard_path_override_);
        if (candidates_.empty()) {
            candidates_.push_back({arg.empty() ? "剪贴板历史为空" : ("未找到包含「" + arg + "」的剪贴板记录"), "", "", false});
        }
        return;
    }

    if (cmd == "cmd") {
        if (arg.empty()) {
            candidates_.push_back({"输入需求，如 /cmd 8080 或 /cmd 磁盘空间", "", "", false});
            return;
        }
        auto local = search_magic_local_commands(arg);
        candidates_.push_back({"✦ 按 Tab 让 AI 生成命令: " + truncate_utf8(arg, 36), "", "", true});
        for (auto &c : local) candidates_.push_back(std::move(c));
        if (candidates_.size() > 1) selected_ = 1;
        return;
    }

    if (cmd == "en" || cmd == "zh" || cmd == "ai") {
        if (arg.empty()) {
            const char *hint = (cmd == "en") ? "输入内容后按 Tab/Enter 译为英文"
                             : (cmd == "zh") ? "输入内容后按 Tab/Enter 译为中文"
                                             : "输入提示词后按 Tab/Enter 生成文本";
            candidates_.push_back({hint, "", "", false});
            return;
        }
        const char *tag = (cmd == "en") ? "译英文" : (cmd == "zh") ? "译中文" : "AI 生成";
        candidates_.push_back({std::string("✦ 按 Tab/Enter ") + tag + ": " + truncate_utf8(arg, 36), "", "", true});
        return;
    }

    candidates_.push_back({buffer_ + " (按 Enter 直接输入)", buffer_, "", false});
}

MagicAction MagicSession::activate_candidate(std::size_t index) {
    if (index >= candidates_.size()) return make_consumed();
    const auto cand = candidates_[index];
    if (cand.is_ai_trigger) {
        return handle_tab();
    }
    if (!cand.fill_buffer.empty()) {
        buffer_ = cand.fill_buffer;
        ++generation_;
        refresh_local();
        return make_consumed();
    }
    if (!cand.commit_text.empty()) {
        std::string out = cand.commit_text;
        clear();
        return make_consumed(std::move(out));
    }
    return make_consumed();
}

MagicAction MagicSession::handle_char(char ch) {
    if (!active_) return {};
    if (ch >= '1' && ch <= '9' && allow_digit_shortcut()) {
        std::size_t idx = static_cast<std::size_t>(ch - '1');
        std::size_t abs_idx = page() * page_size_ + idx;
        if (abs_idx < candidates_.size()) {
            return activate_candidate(abs_idx);
        }
    }
    if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) return make_consumed();
    if (buffer_.size() + 1 > kMaxMagicBufferBytes) return make_consumed();
    buffer_.push_back(ch);
    ++generation_;
    refresh_local();
    return make_consumed();
}

MagicAction MagicSession::handle_utf8(const std::string &utf8) {
    if (!active_ || utf8.empty()) return {};
    if (utf8.size() == 1 && static_cast<unsigned char>(utf8[0]) < 0x80) {
        return handle_char(utf8[0]);
    }
    if (buffer_.size() + utf8.size() > kMaxMagicBufferBytes) return make_consumed();
    buffer_ += utf8;
    ++generation_;
    refresh_local();
    return make_consumed();
}

MagicAction MagicSession::handle_backspace() {
    if (!active_) return {};
    if (buffer_.size() <= 1) {
        clear();
        return make_consumed();
    }
    std::size_t n = buffer_.size() - 1;
    while (n > 0 && (static_cast<unsigned char>(buffer_[n]) & 0xC0) == 0x80) --n;
    buffer_.resize(n);
    ++generation_;
    refresh_local();
    return make_consumed();
}

MagicAction MagicSession::handle_escape() {
    if (!active_) return {};
    clear();
    return make_consumed();
}

MagicAction MagicSession::handle_space() {
    if (!active_) return {};
    if (buffer_ == "/") {
        clear();
        return make_consumed("/");
    }
    if (buffer_.find(' ') == std::string::npos) {
        std::string cmd, arg;
        parse_command(cmd, arg);
        if (cmd == "en" || cmd == "zh" || cmd == "cmd" || cmd == "s" || cmd == "clip" || cmd == "calc" || cmd == "ai") {
            buffer_.push_back(' ');
            ++generation_;
            refresh_local();
            return make_consumed();
        }
        if (selected_ < candidates_.size() && !candidates_[selected_].commit_text.empty()) {
            return activate_candidate(selected_);
        }
        if (selected_ < candidates_.size() && !candidates_[selected_].fill_buffer.empty()) {
            return activate_candidate(selected_);
        }
    }
    if (has_ai_results_) {
        return activate_candidate(selected_);
    }
    std::string cmd, arg;
    parse_command(cmd, arg);
    if (cmd == "date" || cmd == "time" || cmd == "now" || cmd == "calc") {
        if (selected_ < candidates_.size() && !candidates_[selected_].commit_text.empty()) {
            return activate_candidate(selected_);
        }
    }
    if (buffer_.size() + 1 <= kMaxMagicBufferBytes) {
        buffer_.push_back(' ');
        ++generation_;
        refresh_local();
    }
    return make_consumed();
}

MagicAction MagicSession::handle_enter() {
    if (!active_) return {};
    if (buffer_ == "/") {
        clear();
        return make_consumed("/");
    }
    if (selected_ < candidates_.size()) {
        const auto &c = candidates_[selected_];
        if (c.is_ai_trigger) return handle_tab();
        if (!c.commit_text.empty()) return activate_candidate(selected_);
        if (!c.fill_buffer.empty()) return activate_candidate(selected_);
    }
    std::string raw = buffer_;
    clear();
    return make_consumed(std::move(raw));
}

MagicAction MagicSession::handle_tab() {
    if (!active_) return {};
    if (loading_ai_) return make_consumed();
    std::string cmd, arg;
    parse_command(cmd, arg);
    if ((cmd == "en" || cmd == "zh" || cmd == "cmd" || cmd == "ai") && !arg.empty()) {
        loading_ai_ = true;
        has_ai_results_ = false;
        ++generation_;
        candidates_.clear();
        candidates_.push_back({"✦ 正在请求 Spinel AI…", "", "", false});
        selected_ = 0;
        ++revision_;
        MagicAction act;
        act.consumed = true;
        act.trigger_ai = true;
        act.ai_mode = cmd;
        act.ai_query = arg;
        act.ai_generation = generation_;
        return act;
    }
    if (selected_ < candidates_.size()) {
        return activate_candidate(selected_);
    }
    return make_consumed();
}

MagicAction MagicSession::handle_nav(int delta) {
    if (!active_ || candidates_.empty()) return make_consumed();
    const std::size_t n = candidates_.size();
    selected_ = (delta < 0) ? ((selected_ + n - 1) % n) : ((selected_ + 1) % n);
    ++revision_;
    return make_consumed();
}

MagicAction MagicSession::handle_page(int delta) {
    if (!active_ || candidates_.empty()) return make_consumed();
    if (delta < 0 && page() > 0) {
        selected_ = (page() - 1) * page_size_;
        ++revision_;
    } else if (delta > 0 && (page() + 1) * page_size_ < candidates_.size()) {
        selected_ = (page() + 1) * page_size_;
        ++revision_;
    }
    return make_consumed();
}

MagicAction MagicSession::handle_click(std::size_t index_in_page) {
    if (!active_) return {};
    std::size_t abs_idx = page() * page_size_ + index_in_page;
    if (abs_idx >= candidates_.size()) return make_consumed();
    return activate_candidate(abs_idx);
}

void MagicSession::apply_async_ai_results(std::uint64_t gen,
                                          const std::vector<std::string> &lines,
                                          const std::string &error_hint) {
    if (!active_ || gen != generation_) return;
    loading_ai_ = false;
    candidates_.clear();
    selected_ = 0;
    for (const auto &raw : lines) {
        std::string t = trim_ws(raw);
        if (t.empty()) continue;
        candidates_.push_back({"✦ " + collapse_single_line(t), t, "", false});
        if (candidates_.size() >= page_size_) break;
    }
    if (candidates_.empty()) {
        std::string msg = error_hint.empty() ? "AI 未返回结果，按 Esc 取消" : error_hint;
        candidates_.push_back({"⚠ " + truncate_utf8(msg, 56), "", "", false});
        has_ai_results_ = false;
    } else {
        has_ai_results_ = true;
    }
    ++revision_;
}

}  // namespace spinel::ime
