#include "shell/launcher_tools.hpp"
#include "common.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_set>

namespace fs = std::filesystem;

namespace spinel::launcher {
namespace {

std::string lower_ascii(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string format_number_clean(double v) {
    if (!std::isfinite(v)) return {};
    if (std::abs(v) < 1e-12) v = 0.0;
    double rounded = std::round(v);
    if (std::abs(v - rounded) < 1e-9 && std::abs(rounded) < 1e15) {
        return std::to_string(static_cast<long long>(rounded));
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(6) << v;
    std::string s = oss.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}

std::string to_binary_str(uint64_t val) {
    if (val == 0) return "0b0";
    std::string bits;
    while (val > 0) {
        bits.push_back((val & 1ULL) ? '1' : '0');
        val >>= 1;
    }
    std::reverse(bits.begin(), bits.end());
    return "0b" + bits;
}

std::string to_hex_str(uint64_t val) {
    std::ostringstream oss;
    oss << "0x" << std::uppercase << std::hex << val;
    return oss.str();
}

std::string format_epoch_local(long long secs) {
    std::time_t tt = static_cast<std::time_t>(secs);
    struct tm lt{};
    localtime_r(&tt, &lt);
    char buf[64]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
    return buf;
}

std::string format_epoch_utc(long long secs) {
    std::time_t tt = static_cast<std::time_t>(secs);
    struct tm ut{};
    gmtime_r(&tt, &ut);
    char buf[64]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S UTC", &ut);
    return buf;
}

// 1. HEX Color (#RRGGBB or #RGB)
std::optional<InstantToolResult> try_color(const std::string &q) {
    if (q.size() != 7 && q.size() != 4) return std::nullopt;
    if (q[0] != '#') return std::nullopt;
    for (size_t i = 1; i < q.size(); ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(q[i]))) return std::nullopt;
    }
    auto hex_pair = [](char a, char b) -> int {
        auto val = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            return 10 + (std::tolower(static_cast<unsigned char>(c)) - 'a');
        };
        return (val(a) << 4) | val(b);
    };
    int r = (q.size() == 7) ? hex_pair(q[1], q[2]) : hex_pair(q[1], q[1]);
    int g = (q.size() == 7) ? hex_pair(q[3], q[4]) : hex_pair(q[2], q[2]);
    int b = (q.size() == 7) ? hex_pair(q[5], q[6]) : hex_pair(q[3], q[3]);

    double rf = r / 255.0, gf = g / 255.0, bf = b / 255.0;
    double cmax = std::max({rf, gf, bf});
    double cmin = std::min({rf, gf, bf});
    double delta = cmax - cmin;
    double h = 0.0;
    if (delta > 1e-9) {
        if (cmax == rf) h = 60.0 * std::fmod((gf - bf) / delta, 6.0);
        else if (cmax == gf) h = 60.0 * (((bf - rf) / delta) + 2.0);
        else h = 60.0 * (((rf - gf) / delta) + 4.0);
        if (h < 0.0) h += 360.0;
    }
    double l = (cmax + cmin) * 0.5;
    double s = (delta < 1e-9) ? 0.0 : (delta / (1.0 - std::abs(2.0 * l - 1.0)));

    std::string rgb = "rgb(" + std::to_string(r) + ", " + std::to_string(g) + ", " + std::to_string(b) + ")";
    std::string hsl = "hsl(" + std::to_string(static_cast<int>(std::round(h))) + "°, " +
                      std::to_string(static_cast<int>(std::round(s * 100.0))) + "%, " +
                      std::to_string(static_cast<int>(std::round(l * 100.0))) + "%)";
    return InstantToolResult{
        rgb + "  ·  " + hsl,
        "色值换算 (" + q + ") · 回车复制 RGB",
        rgb,
        "复制 RGB ↵"
    };
}

// 2. Base / Radix conversion (0xff, 0b1010, hex 255, bin 42)
std::optional<InstantToolResult> try_radix(const std::string &q_raw) {
    std::string q = lower_ascii(trim_copy(q_raw));
    if (q.rfind("0x", 0) == 0 && q.size() > 2 && q.size() <= 18) {
        for (size_t i = 2; i < q.size(); ++i) {
            if (!std::isxdigit(static_cast<unsigned char>(q[i]))) return std::nullopt;
        }
        uint64_t v = std::strtoull(q.c_str() + 2, nullptr, 16);
        std::string dec = std::to_string(v);
        return InstantToolResult{
            "= " + dec + "  (" + to_binary_str(v) + ")",
            "十六进制 " + q_raw + " → 十进制 / 二进制",
            dec,
            "复制 ↵"
        };
    }
    if (q.rfind("0b", 0) == 0 && q.size() > 2 && q.size() <= 66) {
        uint64_t v = 0;
        for (size_t i = 2; i < q.size(); ++i) {
            if (q[i] != '0' && q[i] != '1') return std::nullopt;
            v = (v << 1) | static_cast<uint64_t>(q[i] - '0');
        }
        std::string dec = std::to_string(v);
        return InstantToolResult{
            "= " + dec + "  (" + to_hex_str(v) + ")",
            "二进制 " + q_raw + " → 十进制 / 十六进制",
            dec,
            "复制 ↵"
        };
    }
    if (q.rfind("hex ", 0) == 0 || q.rfind("bin ", 0) == 0) {
        bool want_hex = (q[0] == 'h');
        std::string rest = trim_copy(q.substr(4));
        if (rest.empty()) return std::nullopt;
        for (char c : rest) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
        }
        uint64_t v = std::strtoull(rest.c_str(), nullptr, 10);
        std::string out = want_hex ? to_hex_str(v) : to_binary_str(v);
        return InstantToolResult{
            "= " + out,
            std::string("十进制 ") + rest + (want_hex ? " → 十六进制" : " → 二进制"),
            out,
            "复制 ↵"
        };
    }
    return std::nullopt;
}

// 3. Unix Timestamp converter (ts, now, ts 1704192000, or bare 10/13-digit epoch)
std::optional<InstantToolResult> try_timestamp(const std::string &q_raw) {
    std::string q = lower_ascii(trim_copy(q_raw));
    if (q == "ts" || q == "now" || q == "timestamp" || q == "时间戳") {
        long long now = static_cast<long long>(std::time(nullptr));
        std::string now_s = std::to_string(now);
        return InstantToolResult{
            now_s + "  ·  " + format_epoch_local(now),
            "当前 Unix 时间戳 (秒) · " + format_epoch_utc(now),
            now_s,
            "复制 ↵"
        };
    }

    std::string num_str;
    bool explicit_ts = false;
    if (q.rfind("ts ", 0) == 0) {
        num_str = trim_copy(q.substr(3));
        explicit_ts = true;
    } else if (q.size() == 10 || q.size() == 13) {
        num_str = q;
    } else {
        return std::nullopt;
    }

    if (num_str.empty()) return std::nullopt;
    for (char c : num_str) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
    }
    long long raw_v = std::strtoll(num_str.c_str(), nullptr, 10);
    bool is_ms = (num_str.size() >= 13);
    long long secs = is_ms ? (raw_v / 1000LL) : raw_v;
    if (!explicit_ts && (secs < 1000000000LL || secs > 4102444800LL)) return std::nullopt;  // 2001..2100

    std::string local_s = format_epoch_local(secs);
    return InstantToolResult{
        local_s,
        "Unix 时间戳 (" + std::string(is_ms ? "毫秒" : "秒") + ") · " + format_epoch_utc(secs),
        local_s,
        "复制 ↵"
    };
}

// 4. Unit converter ("256mb to gb", "32c to f", "100km to mi", "5kg to lb", "180cm to ft")
std::optional<InstantToolResult> try_unit_convert(const std::string &q_raw) {
    std::string q = lower_ascii(trim_copy(q_raw));
    size_t sep = q.find(" to ");
    size_t sep_len = 4;
    if (sep == std::string::npos) {
        sep = q.find(" in ");
        sep_len = 4;
    }
    if (sep == std::string::npos) return std::nullopt;

    std::string lhs = trim_copy(q.substr(0, sep));
    std::string dst_unit = trim_copy(q.substr(sep + sep_len));
    if (lhs.empty() || dst_unit.empty()) return std::nullopt;

    char *endp = nullptr;
    double val = std::strtod(lhs.c_str(), &endp);
    if (!endp || endp == lhs.c_str() || !std::isfinite(val)) return std::nullopt;
    std::string src_unit = trim_copy(std::string(endp));
    if (src_unit.empty()) return std::nullopt;

    // Temperature
    if ((src_unit == "c" || src_unit == "°c") && (dst_unit == "f" || dst_unit == "°f")) {
        double out = val * 9.0 / 5.0 + 32.0;
        std::string s = format_number_clean(out) + " °F";
        return InstantToolResult{"= " + s, "温度换算: " + format_number_clean(val) + " °C → °F", s, "复制 ↵"};
    }
    if ((src_unit == "f" || src_unit == "°f") && (dst_unit == "c" || dst_unit == "°c")) {
        double out = (val - 32.0) * 5.0 / 9.0;
        std::string s = format_number_clean(out) + " °C";
        return InstantToolResult{"= " + s, "温度换算: " + format_number_clean(val) + " °F → °C", s, "复制 ↵"};
    }

    struct ScaleTable {
        const char *category;
        std::vector<std::pair<std::string, double>> units;
    };
    static const std::vector<ScaleTable> kTables = {
        {"数据存储 (1024)", {{"b", 1.0}, {"kb", 1024.0}, {"kib", 1024.0}, {"mb", 1048576.0}, {"mib", 1048576.0},
                           {"gb", 1073741824.0}, {"gib", 1073741824.0}, {"tb", 1099511627776.0}, {"tib", 1099511627776.0}}},
        {"长度", {{"mm", 0.001}, {"cm", 0.01}, {"m", 1.0}, {"km", 1000.0},
                 {"in", 0.0254}, {"ft", 0.3048}, {"yd", 0.9144}, {"mi", 1609.344}}},
        {"重量", {{"mg", 0.001}, {"g", 1.0}, {"kg", 1000.0}, {"t", 1000000.0},
                 {"oz", 28.349523125}, {"lb", 453.59237}, {"lbs", 453.59237}}},
        {"时间", {{"ms", 0.001}, {"s", 1.0}, {"sec", 1.0}, {"min", 60.0}, {"m", 60.0},
                 {"h", 3600.0}, {"hr", 3600.0}, {"d", 86400.0}, {"day", 86400.0}}}
    };

    for (const auto &tbl : kTables) {
        double src_f = 0.0, dst_f = 0.0;
        for (const auto &u : tbl.units) {
            if (u.first == src_unit) src_f = u.second;
            if (u.first == dst_unit) dst_f = u.second;
        }
        if (src_f > 0.0 && dst_f > 0.0) {
            double out = val * (src_f / dst_f);
            std::string unit_disp = dst_unit;
            for (char &c : unit_disp) {
                if (tbl.category[0] == '数' || tbl.category[0] == '\xe6') {
                    // Uppercase data units like GB, MB
                    if (dst_unit == "kb" || dst_unit == "mb" || dst_unit == "gb" || dst_unit == "tb" || dst_unit == "b") {
                        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    }
                }
            }
            std::string num = format_number_clean(out);
            std::string full = num + " " + unit_disp;
            return InstantToolResult{
                "= " + full,
                std::string(tbl.category) + "换算 · " + q_raw,
                num,
                "复制 ↵"
            };
        }
    }
    return std::nullopt;
}

// 5. Safe Recursive-Descent Math Expression Evaluator
class MathParser {
public:
    explicit MathParser(std::string s) : s_(std::move(s)) {}

    bool eval(double &out) {
        pos_ = 0;
        has_op_or_fn_ = false;
        double v = parse_expr();
        skip_ws();
        if (err_ || pos_ != s_.size() || !std::isfinite(v)) return false;
        out = v;
        return true;
    }

    bool has_op_or_fn() const { return has_op_or_fn_; }

private:
    std::string s_;
    size_t pos_ = 0;
    bool err_ = false;
    bool has_op_or_fn_ = false;
    int depth_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool match(char c) {
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    double parse_expr() {
        double v = parse_term();
        while (!err_) {
            if (match('+')) {
                has_op_or_fn_ = true;
                v += parse_term();
            } else if (match('-')) {
                has_op_or_fn_ = true;
                v -= parse_term();
            } else {
                break;
            }
        }
        return v;
    }

    double parse_term() {
        double v = parse_power();
        while (!err_) {
            if (match('*')) {
                has_op_or_fn_ = true;
                v *= parse_power();
            } else if (match('/')) {
                has_op_or_fn_ = true;
                double d = parse_power();
                if (std::abs(d) < 1e-18) { err_ = true; return 0.0; }
                v /= d;
            } else if (match('%')) {
                has_op_or_fn_ = true;
                double d = parse_power();
                if (std::abs(d) < 1e-18) { err_ = true; return 0.0; }
                v = std::fmod(v, d);
            } else {
                break;
            }
        }
        return v;
    }

    double parse_power() {
        double base = parse_unary();
        if (!err_ && match('^')) {
            has_op_or_fn_ = true;
            double exp = parse_power();
            base = std::pow(base, exp);
        }
        return base;
    }

    double parse_unary() {
        skip_ws();
        if (match('+')) return parse_unary();
        if (match('-')) {
            has_op_or_fn_ = true;
            return -parse_unary();
        }
        return parse_primary();
    }

    double parse_primary() {
        skip_ws();
        if (++depth_ > 48) { err_ = true; return 0.0; }
        struct Guard { int &d; ~Guard() { --d; } } g{depth_};

        if (match('(')) {
            has_op_or_fn_ = true;
            double v = parse_expr();
            if (!match(')')) err_ = true;
            return v;
        }

        if (pos_ < s_.size() && std::isalpha(static_cast<unsigned char>(s_[pos_]))) {
            size_t start = pos_;
            while (pos_ < s_.size() && std::isalpha(static_cast<unsigned char>(s_[pos_]))) ++pos_;
            std::string ident = lower_ascii(s_.substr(start, pos_ - start));
            if (ident == "pi") { has_op_or_fn_ = true; return 3.14159265358979323846; }
            if (ident == "e") { has_op_or_fn_ = true; return 2.71828182845904523536; }
            if (match('(')) {
                has_op_or_fn_ = true;
                double arg = parse_expr();
                if (!match(')')) { err_ = true; return 0.0; }
                if (ident == "sqrt") { if (arg < 0) { err_ = true; return 0.0; } return std::sqrt(arg); }
                if (ident == "abs") return std::abs(arg);
                if (ident == "sin") return std::sin(arg);
                if (ident == "cos") return std::cos(arg);
                if (ident == "tan") return std::tan(arg);
                if (ident == "ln") { if (arg <= 0) { err_ = true; return 0.0; } return std::log(arg); }
                if (ident == "log" || ident == "log10") { if (arg <= 0) { err_ = true; return 0.0; } return std::log10(arg); }
                if (ident == "round") return std::round(arg);
                if (ident == "floor") return std::floor(arg);
                if (ident == "ceil") return std::ceil(arg);
            }
            err_ = true;
            return 0.0;
        }

        if (pos_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[pos_])) || s_[pos_] == '.')) {
            const char *begin = s_.c_str() + pos_;
            char *endp = nullptr;
            double v = std::strtod(begin, &endp);
            if (!endp || endp == begin) { err_ = true; return 0.0; }
            pos_ = static_cast<size_t>(endp - s_.c_str());
            return v;
        }

        err_ = true;
        return 0.0;
    }
};

std::optional<InstantToolResult> try_math(const std::string &q_raw) {
    std::string q = trim_copy(q_raw);
    bool explicit_eq = false;
    if (!q.empty() && q[0] == '=') {
        explicit_eq = true;
        q = trim_copy(q.substr(1));
    }
    if (q.empty()) return std::nullopt;
    // Normalize common full-width operators
    std::string norm;
    norm.reserve(q.size());
    for (size_t i = 0; i < q.size(); ++i) {
        if (i + 2 < q.size() && q.compare(i, 3, "×") == 0) { norm.push_back('*'); i += 2; }
        else if (i + 2 < q.size() && q.compare(i, 3, "÷") == 0) { norm.push_back('/'); i += 2; }
        else if (i + 2 < q.size() && q.compare(i, 3, "（") == 0) { norm.push_back('('); i += 2; }
        else if (i + 2 < q.size() && q.compare(i, 3, "）") == 0) { norm.push_back(')'); i += 2; }
        else norm.push_back(q[i]);
    }
    MathParser parser(norm);
    double val = 0.0;
    if (!parser.eval(val)) return std::nullopt;
    if (!explicit_eq && !parser.has_op_or_fn()) return std::nullopt;
    std::string res = format_number_clean(val);
    if (res.empty()) return std::nullopt;
    return InstantToolResult{
        "= " + res,
        "计算结果 (" + q + ") · 回车直接复制",
        res,
        "复制 ↵"
    };
}

}  // namespace

std::optional<InstantToolResult> evaluate_instant_tool(const std::string &raw_query) {
    std::string q = trim_copy(raw_query);
    if (q.empty()) return std::nullopt;
    if (auto c = try_color(q)) return c;
    if (auto r = try_radix(q)) return r;
    if (auto t = try_timestamp(q)) return t;
    if (auto u = try_unit_convert(q)) return u;
    if (auto m = try_math(q)) return m;
    return std::nullopt;
}

std::vector<LocalFileMatch> search_local_files(const std::string &raw_query,
                                               const fs::path &home_root,
                                               size_t max_results,
                                               const std::atomic<bool> *cancel) {
    std::vector<LocalFileMatch> results;
    std::string q = lower_ascii(trim_copy(raw_query));
    if (q.empty() || home_root.empty() || max_results == 0) return results;

    static const std::unordered_set<std::string> kSkipDirs = {
        ".git", ".svn", ".hg", "node_modules", "build", "dist", "out", "target",
        "__pycache__", ".cache", ".venv", "venv", ".npm", ".cargo", ".rustup",
        ".local", ".mozilla", ".config", "snap", ".steam", ".wine"
    };

    std::vector<fs::path> roots;
    std::error_code ec;
    for (const char *sub : {"Desktop", "Documents", "Downloads", "Pictures", "Videos", "Music", "Code", "Projects"}) {
        fs::path cand = home_root / sub;
        if (fs::is_directory(cand, ec)) roots.push_back(cand);
    }

    size_t visited = 0;
    constexpr size_t kMaxVisited = 6000;
    constexpr int kMaxDepth = 4;

    auto score_entry = [&](const fs::path &p, bool is_dir) {
        std::string name = p.filename().string();
        if (name.empty() || name.front() == '.') return;
        std::string low = lower_ascii(name);
        int sc = 0;
        if (low == q) sc = 400;
        else if (low.rfind(q, 0) == 0) sc = 300;
        else if (low.find(q) != std::string::npos) sc = 200;
        if (sc > 0) {
            if (!is_dir) sc += 20;
            results.push_back({name, p, is_dir, sc});
        }
    };

    // Scan immediate children of home_root (depth 0)
    for (const auto &entry : fs::directory_iterator(home_root, fs::directory_options::skip_permission_denied, ec)) {
        if (cancel && cancel->load()) return {};
        if (++visited > kMaxVisited) break;
        std::string n = entry.path().filename().string();
        if (n.empty() || n.front() == '.') continue;
        score_entry(entry.path(), entry.is_directory(ec));
    }

    for (const auto &root : roots) {
        if (cancel && cancel->load()) return {};
        if (visited > kMaxVisited) break;
        auto it = fs::recursive_directory_iterator(
            root, fs::directory_options::skip_permission_denied, ec);
        auto end = fs::recursive_directory_iterator();
        for (; !ec && it != end; it.increment(ec)) {
            if (cancel && cancel->load()) return {};
            if (++visited > kMaxVisited) break;
            std::string n = it->path().filename().string();
            bool is_dir = it->is_directory(ec);
            if (n.empty() || n.front() == '.' || (is_dir && kSkipDirs.count(n))) {
                if (is_dir) it.disable_recursion_pending();
                continue;
            }
            if (is_dir && it.depth() >= kMaxDepth) {
                it.disable_recursion_pending();
            }
            score_entry(it->path(), is_dir);
        }
    }

    std::sort(results.begin(), results.end(), [](const LocalFileMatch &a, const LocalFileMatch &b) {
        if (a.score != b.score) return a.score > b.score;
        return a.path.string().size() < b.path.string().size();
    });
    if (results.size() > max_results) results.resize(max_results);
    return results;
}

}  // namespace spinel::launcher
