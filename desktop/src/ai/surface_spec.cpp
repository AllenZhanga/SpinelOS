#include "ai/surface_spec.hpp"
#include "ai/json_util.hpp"
#include "common.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

namespace fs = std::filesystem;

namespace spinel::ai {

namespace {

bool is_allowed_block_type(const std::string &t) {
    return t == "summary" || t == "kv_metrics" || t == "status_list" ||
           t == "diff" || t == "table_preview" || t == "image_compare" ||
           t == "controls" || t == "note";
}

std::string sanitize_tone(const std::string &t, const char *def_val) {
    if (t == "primary" || t == "default" || t == "danger" ||
        t == "info" || t == "ok" || t == "warn") {
        return t;
    }
    return def_val;
}

bool append_validated_block(const std::string &elem, std::vector<std::string> &valid_blocks) {
    if (valid_blocks.size() >= 24) return false;
    std::string trimmed = trim_copy(elem);
    if (trimmed.empty() || trimmed.front() != '{') return false;
    std::string btype;
    json_parse_object_str(trimmed, [&](const std::string &bk, const std::string &bv, const std::string &) {
        if (bk == "type") btype = trim_copy(bv);
    });
    if (!is_allowed_block_type(btype)) return false;
    valid_blocks.push_back(std::move(trimmed));
    return true;
}

void append_validated_action(const std::string &elem, std::vector<SurfaceActionSpec> &actions) {
    if (actions.size() >= 6) return;
    std::map<std::string, std::string> amap;
    if (!json_parse_flat_object(elem, amap)) return;
    SurfaceActionSpec act;
    act.id = trim_copy(amap["id"]);
    act.label = trim_copy(amap["label"]);
    act.tone = sanitize_tone(trim_copy(amap["tone"]), "default");
    act.cmd = trim_copy(amap["cmd"]);
    if (act.id.empty() || act.label.empty()) return;
    if (!is_safe_surface_ipc_cmd(act.cmd)) {
        act.cmd.clear();
    }
    actions.push_back(std::move(act));
}

std::string join_blocks_json(const std::vector<std::string> &valid_blocks) {
    std::ostringstream bss;
    bss << "[";
    for (size_t i = 0; i < valid_blocks.size(); ++i) {
        if (i > 0) bss << ",";
        bss << valid_blocks[i];
    }
    bss << "]";
    return bss.str();
}

void skip_ws(const std::string &s, size_t &pos) {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
    }
}

bool scan_balanced_braces(const std::string &s, size_t &pos, char open_ch, char close_ch, std::string &slice_out) {
    skip_ws(s, pos);
    if (pos >= s.size() || s[pos] != open_ch) return false;
    size_t start = pos;
    int depth = 0;
    bool in_str = false;
    while (pos < s.size()) {
        char ch = s[pos++];
        if (in_str) {
            if (ch == '\\' && pos < s.size()) ++pos;
            else if (ch == '"') in_str = false;
        } else {
            if (ch == '"') in_str = true;
            else if (ch == open_ch) ++depth;
            else if (ch == close_ch) {
                --depth;
                if (depth == 0) {
                    slice_out = s.substr(start, pos - start);
                    return true;
                }
            }
        }
    }
    return false;
}

}  // namespace

std::string surface_dir() {
    if (const char *ov = std::getenv("SPINEL_SURFACE_DIR"); ov && *ov) {
        return ov;
    }
    const char *rt = std::getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) {
        return (fs::path(rt) / "spinelos/surfaces").string();
    }
    return "/tmp/spinelos-" + std::to_string(static_cast<long long>(::getuid())) + "/surfaces";
}

bool is_valid_surface_id(const std::string &id) {
    if (id.empty() || id.size() > 64) return false;
    for (unsigned char c : id) {
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

std::string generate_surface_id() {
    static std::atomic<unsigned long long> seq{0};
    long long ts = static_cast<long long>(std::time(nullptr));
    return "sf-" + std::to_string(ts) + "-" + std::to_string(seq.fetch_add(1) + 1);
}

bool is_safe_surface_ipc_cmd(const std::string &cmd) {
    std::string c = trim_copy(cmd);
    if (c.empty()) return true;  // Empty cmd returns decision to caller only.
    if (c.find('\n') != std::string::npos || c.find('\r') != std::string::npos) return false;
    if (c == "handoff" || c == "doctor:open" || c == "store:open" ||
        c == "games:open" || c == "monitor:procs-get" ||
        c == "monitor:memory-clean" ||
        c == "batch:apply" || c == "batch:undo" ||
        c == "sandbox:diff" || c == "sandbox:diff:async" ||
        c == "sandbox:merge" || c == "sandbox:undo" ||
        c == "sys:free-memory" || c == "telemetry:refresh") {
        return true;
    }
    auto check_suffix_safe = [](const std::string &s) {
        for (unsigned char ch : s) {
            if (ch < 0x20 || ch == '"' || ch == '\'' || ch == '`' || ch == '$') return false;
        }
        return !s.empty();
    };
    if (c.rfind("files:open:", 0) == 0) {
        std::string p = c.substr(11);
        return check_suffix_safe(p) && !p.empty() && p.front() == '/' && p.find("..") == std::string::npos;
    }
    if (c.rfind("settings:open:", 0) == 0) return check_suffix_safe(c.substr(14));
    if (c.rfind("monitor:open:", 0) == 0) return check_suffix_safe(c.substr(13));
    if (c.rfind("store:open:", 0) == 0) return check_suffix_safe(c.substr(11));
    if (c.rfind("devices:open:", 0) == 0) return check_suffix_safe(c.substr(13));
    if (c.rfind("perf:toggle-", 0) == 0) return c == "perf:toggle-gamemode" || c == "perf:toggle-fsr";
    if (c.rfind("system:power-profile:", 0) == 0) {
        std::string p = c.substr(21);
        return p == "power-saver" || p == "balanced" || p == "performance";
    }
    return false;
}

bool parse_and_validate_surface_json(const std::string &raw_json,
                                     SurfaceSpec &out_spec,
                                     std::string &err_out) {
    err_out.clear();
    if (raw_json.size() > 512 * 1024) {
        err_out = "Surface JSON 超出 512 KiB 安全限制";
        return false;
    }

    SurfaceSpec spec;
    std::string blocks_raw;
    std::string actions_raw;
    std::string summary_shortcut;

    bool ok = json_parse_object_str(raw_json, [&](const std::string &k, const std::string &v, const std::string &raw) {
        if (k == "id") spec.id = trim_copy(v);
        else if (k == "title") spec.title = trim_copy(v);
        else if (k == "subtitle") spec.subtitle = trim_copy(v);
        else if (k == "source") spec.source = trim_copy(v);
        else if (k == "badge") spec.badge = trim_copy(v);
        else if (k == "tone") spec.tone = sanitize_tone(trim_copy(v), "info");
        else if (k == "summary") summary_shortcut = trim_copy(v);
        else if (k == "blocks" && !raw.empty() && raw.front() == '[') blocks_raw = raw;
        else if (k == "actions" && !raw.empty() && raw.front() == '[') actions_raw = raw;
        else if (k == "handoff_title") spec.handoff_title = trim_copy(v);
        else if (k == "handoff_notes") spec.handoff_notes = v;
        else if (k == "batch_plan" && !raw.empty() && raw.front() == '[') spec.batch_plan_json = raw;
        else if (k == "sandbox_merge" && !raw.empty() && raw.front() == '[') spec.sandbox_merge_json = raw;
        else if (k == "timeout_ms") {
            long long t = json_scalar_i64(v, 120000);
            spec.timeout_ms = static_cast<int>(std::clamp(t, 500LL, 300000LL));
        } else if (k == "async") {
            spec.async = json_scalar_bool(v, false);
        }
    });

    if (!ok) {
        err_out = "Surface JSON 解析失败";
        return false;
    }
    if (spec.title.empty()) {
        err_out = "Surface 缺少必填字段 title";
        return false;
    }
    if (spec.title.size() > 160) spec.title = spec.title.substr(0, 160);
    if (spec.source.empty()) spec.source = "SpinelOS";
    if (spec.id.empty()) spec.id = generate_surface_id();
    if (!is_valid_surface_id(spec.id)) {
        err_out = "Surface id 格式非法";
        return false;
    }

    // Validate blocks array
    std::vector<std::string> valid_blocks;
    if (!blocks_raw.empty()) {
        bool parse_arr_ok = json_parse_array_str(blocks_raw, [&](const std::string &elem) {
            append_validated_block(elem, valid_blocks);
        });
        if (!parse_arr_ok) {
            err_out = "Surface blocks 数组格式无效";
            return false;
        }
    }
    if (!summary_shortcut.empty() && valid_blocks.empty()) {
        valid_blocks.push_back("{\"type\":\"summary\",\"text\":\"" + json_escape(summary_shortcut) + "\"}");
    }
    spec.blocks_json = join_blocks_json(valid_blocks);

    // Validate actions array
    if (!actions_raw.empty()) {
        json_parse_array_str(actions_raw, [&](const std::string &elem) {
            append_validated_action(elem, spec.actions);
        });
    }
    if (spec.actions.empty()) {
        spec.actions.push_back({"confirm", "确认", "primary", ""});
        spec.actions.push_back({"cancel", "取消", "default", ""});
    }

    out_spec = std::move(spec);
    return true;
}

bool parse_partial_surface_json(const std::string &partial_json,
                                SurfaceSpec &out_partial,
                                size_t &blocks_count_out) {
    blocks_count_out = 0;
    SurfaceSpec spec;
    spec.id = "streaming";
    std::vector<std::string> valid_blocks;

    size_t pos = 0;
    skip_ws(partial_json, pos);
    if (pos >= partial_json.size() || partial_json[pos] != '{') {
        return false;
    }
    ++pos;

    while (pos < partial_json.size()) {
        skip_ws(partial_json, pos);
        if (pos >= partial_json.size() || partial_json[pos] == '}') break;
        if (partial_json[pos] == ',') {
            ++pos;
            skip_ws(partial_json, pos);
        }
        if (pos >= partial_json.size() || partial_json[pos] != '"') break;

        std::string key;
        if (!json_parse_string(partial_json, pos, key)) break;
        skip_ws(partial_json, pos);
        if (pos >= partial_json.size() || partial_json[pos] != ':') break;
        ++pos;
        skip_ws(partial_json, pos);
        if (pos >= partial_json.size()) break;

        char vch = partial_json[pos];
        if (vch == '"') {
            std::string val;
            if (!json_parse_string(partial_json, pos, val)) break;
            if (key == "title") spec.title = trim_copy(val);
            else if (key == "subtitle") spec.subtitle = trim_copy(val);
            else if (key == "badge") spec.badge = trim_copy(val);
            else if (key == "tone") spec.tone = sanitize_tone(trim_copy(val), "info");
            else if (key == "source") spec.source = trim_copy(val);
        } else if (vch == '[') {
            if (key == "blocks" || key == "actions") {
                ++pos;
                while (pos < partial_json.size()) {
                    skip_ws(partial_json, pos);
                    if (pos >= partial_json.size()) break;
                    if (partial_json[pos] == ',') {
                        ++pos;
                        skip_ws(partial_json, pos);
                    }
                    if (pos >= partial_json.size() || partial_json[pos] == ']') {
                        if (pos < partial_json.size()) ++pos;
                        break;
                    }
                    if (partial_json[pos] != '{') break;
                    std::string elem;
                    if (!scan_balanced_braces(partial_json, pos, '{', '}', elem)) {
                        // Incomplete trailing object still streaming; stop loop cleanly.
                        pos = partial_json.size();
                        break;
                    }
                    if (key == "blocks") append_validated_block(elem, valid_blocks);
                    else append_validated_action(elem, spec.actions);
                }
            } else {
                std::string unused;
                if (!scan_balanced_braces(partial_json, pos, '[', ']', unused)) break;
            }
        } else if (vch == '{') {
            std::string unused;
            if (!scan_balanced_braces(partial_json, pos, '{', '}', unused)) break;
        } else {
            while (pos < partial_json.size() && partial_json[pos] != ',' &&
                   partial_json[pos] != '}' && !std::isspace(static_cast<unsigned char>(partial_json[pos]))) {
                ++pos;
            }
        }
    }

    spec.blocks_json = join_blocks_json(valid_blocks);
    blocks_count_out = valid_blocks.size();
    if (spec.title.empty() && valid_blocks.empty()) {
        return false;
    }
    if (spec.title.empty()) spec.title = "正在实时编译交互卡片...";
    out_partial = std::move(spec);
    return true;
}

std::string serialize_surface_json(const SurfaceSpec &spec) {
    std::ostringstream oss;
    oss << "{"
        << "\"id\":\"" << json_escape(spec.id) << "\","
        << "\"title\":\"" << json_escape(spec.title) << "\","
        << "\"subtitle\":\"" << json_escape(spec.subtitle) << "\","
        << "\"source\":\"" << json_escape(spec.source) << "\","
        << "\"badge\":\"" << json_escape(spec.badge) << "\","
        << "\"tone\":\"" << json_escape(spec.tone) << "\","
        << "\"blocks\":" << (spec.blocks_json.empty() ? "[]" : spec.blocks_json) << ","
        << "\"actions\":[";
    for (size_t i = 0; i < spec.actions.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "{\"id\":\"" << json_escape(spec.actions[i].id) << "\","
            << "\"label\":\"" << json_escape(spec.actions[i].label) << "\","
            << "\"tone\":\"" << json_escape(spec.actions[i].tone) << "\","
            << "\"cmd\":\"" << json_escape(spec.actions[i].cmd) << "\"}";
    }
    oss << "]";
    if (!spec.handoff_title.empty()) {
        oss << ",\"handoff_title\":\"" << json_escape(spec.handoff_title) << "\"";
    }
    if (!spec.handoff_notes.empty()) {
        oss << ",\"handoff_notes\":\"" << json_escape(spec.handoff_notes) << "\"";
    }
    if (!spec.batch_plan_json.empty()) {
        oss << ",\"batch_plan\":" << spec.batch_plan_json;
    }
    if (!spec.sandbox_merge_json.empty()) {
        oss << ",\"sandbox_merge\":" << spec.sandbox_merge_json;
    }
    oss << "}";
    return oss.str();
}

bool write_surface_file(const SurfaceSpec &spec, std::string &path_out) {
    path_out.clear();
    if (!is_valid_surface_id(spec.id)) return false;
    std::error_code ec;
    fs::path dir(surface_dir());
    fs::create_directories(dir, ec);
    if (ec) return false;
    ::chmod(dir.c_str(), 0700);

    fs::path dst = dir / (spec.id + ".json");
    std::string payload = serialize_surface_json(spec);
    int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < payload.size()) {
        ssize_t w = ::write(fd, payload.data() + off, payload.size() - off);
        if (w <= 0) {
            ok = false;
            break;
        }
        off += static_cast<size_t>(w);
    }
    ::fchmod(fd, 0600);
    ::close(fd);
    if (ok) path_out = dst.string();
    return ok;
}

bool read_surface_file(const std::string &surface_id, std::string &raw_json_out) {
    raw_json_out.clear();
    if (!is_valid_surface_id(surface_id)) return false;
    fs::path p = fs::path(surface_dir()) / (surface_id + ".json");
    std::ifstream ifs(p);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    raw_json_out = oss.str();
    return !raw_json_out.empty();
}

void remove_surface_file(const std::string &surface_id) {
    if (!is_valid_surface_id(surface_id)) return;
    std::error_code ec;
    fs::remove(fs::path(surface_dir()) / (surface_id + ".json"), ec);
}

}  // namespace spinel::ai
