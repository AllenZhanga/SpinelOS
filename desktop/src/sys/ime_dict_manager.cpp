#include "sys/ime_dict_manager.hpp"
#include "common.hpp"
#include "ime/control.hpp"
#include "system_control.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace {

std::mutex &dict_mutex() {
    static std::mutex m;
    return m;
}

fs::path ime_data_dir() {
    const char *xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && *xdg) return fs::path(xdg) / "spinel-ime";
    return fs::path(home_dir()) / ".local/share/spinel-ime";
}

fs::path dict_root_dir() { return ime_data_dir() / "dictionaries"; }
fs::path packs_dir() { return dict_root_dir() / "packs"; }
fs::path manifest_path() { return dict_root_dir() / "manifest.tsv"; }
fs::path custom_phrases_path() { return dict_root_dir() / "custom_phrases.tsv"; }
fs::path merged_dict_path() { return dict_root_dir() / "merged.spindict"; }

bool is_safe_pack_id(const std::string &id) {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_';
    });
}

std::string sanitize_tsv_field(std::string s) {
    for (char &c : s) {
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    }
    return trim_copy(s);
}

bool valid_utf8_no_ctrl(const std::string &text) {
    if (text.empty() || text.size() > 256) return false;
    for (unsigned char c : text) {
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

std::string normalize_phrase_pinyin(const std::string &raw, bool &ok) {
    ok = false;
    std::string out;
    std::size_t letters = 0;
    std::string tok;
    std::istringstream iss(raw);
    while (iss >> tok) {
        std::string norm;
        for (std::size_t i = 0; i < tok.size(); ++i) {
            const auto b = static_cast<unsigned char>(tok[i]);
            if (b == 0xc3 && i + 1 < tok.size() &&
                (static_cast<unsigned char>(tok[i + 1]) == 0xbc ||
                 static_cast<unsigned char>(tok[i + 1]) == 0x9c)) {
                norm.push_back('v');
                ++i;
            } else if (std::isalpha(b)) {
                norm.push_back(static_cast<char>(std::tolower(b)));
            } else if (b >= '1' && b <= '5' && i + 1 == tok.size() && !norm.empty()) {
                // strip trailing tone digit
            } else {
                return {};
            }
        }
        if (norm.empty() || norm.size() > 6) return {};
        letters += norm.size();
        if (letters > 128) return {};
        if (!out.empty()) out.push_back(' ');
        out.append(norm);
    }
    ok = !out.empty();
    return out;
}

std::string find_ime_query_binary() {
    if (const char *env = std::getenv("SPINEL_IME_QUERY"); env && *env) {
        std::error_code ec;
        if (fs::is_regular_file(env, ec) && !ec) return env;
    }
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        const fs::path sibling = exe.parent_path() / "spinel-ime-query";
        if (fs::is_regular_file(sibling, ec) && !ec) return sibling.string();
    }
    if (fs::is_regular_file("/usr/local/bin/spinel-ime-query", ec) && !ec) {
        return "/usr/local/bin/spinel-ime-query";
    }
    if (has_executable("spinel-ime-query")) return "spinel-ime-query";
    return {};
}

std::string find_base_system_dict() {
    if (const char *env = std::getenv("SPINEL_IME_BASE_DICT"); env && *env) {
        std::error_code ec;
        if (fs::is_regular_file(env, ec) && !ec) return env;
    }
    std::error_code ec;
    if (fs::is_regular_file("/usr/local/share/spinel-ime/system.spindict", ec) && !ec) {
        return "/usr/local/share/spinel-ime/system.spindict";
    }
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        const fs::path rel = exe.parent_path().parent_path() / "share/spinel-ime/system.spindict";
        if (fs::is_regular_file(rel, ec) && !ec) return rel.string();
    }
    return {};
}

std::string current_timestamp_str() {
    const std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
    localtime_r(&now, &tm_buf);
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_buf);
    return buf;
}

std::string generate_pack_id() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return "pack-" + std::to_string(ms);
}

bool atomic_write_text(const fs::path &path, const std::string &content, std::string &error) {
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "无法创建词库目录: " + ec.message();
        return false;
    }
    const fs::path tmp = path.string() + ".tmp";
    if (!write_text_file(tmp.string(), content)) {
        error = "写入文件失败: " + path.filename().string();
        return false;
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        error = "保存文件失败: " + ec.message();
        return false;
    }
    return true;
}

std::vector<ImeDictPackInfo> read_manifest() {
    std::vector<ImeDictPackInfo> packs;
    std::ifstream ifs(manifest_path());
    if (!ifs.is_open()) return packs;
    std::string line;
    while (std::getline(ifs, line)) {
        line = trim_copy(line);
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cols;
        std::stringstream ss(line);
        std::string col;
        while (std::getline(ss, col, '\t')) cols.push_back(col);
        if (cols.size() < 5 || !is_safe_pack_id(cols[0])) continue;
        ImeDictPackInfo info;
        info.id = cols[0];
        info.name = cols[1];
        info.format = cols[2];
        info.enabled = (cols[3] == "1" || cols[3] == "true");
        std::uint64_t entries = 0;
        const auto parsed = std::from_chars(cols[4].data(), cols[4].data() + cols[4].size(), entries);
        if (parsed.ec == std::errc{}) info.entries = entries;
        if (cols.size() > 5) info.added_at = cols[5];
        packs.push_back(std::move(info));
    }
    return packs;
}

bool save_manifest(const std::vector<ImeDictPackInfo> &packs, std::string &error) {
    std::string out = "# SpinelOS IME Dictionary Packs v1\n";
    for (const auto &p : packs) {
        if (!is_safe_pack_id(p.id)) continue;
        out += p.id + "\t" + sanitize_tsv_field(p.name) + "\t" +
               sanitize_tsv_field(p.format) + "\t" + (p.enabled ? "1" : "0") + "\t" +
               std::to_string(p.entries) + "\t" + sanitize_tsv_field(p.added_at) + "\n";
    }
    return atomic_write_text(manifest_path(), out, error);
}

std::vector<ImeCustomPhrase> read_custom_phrases() {
    std::vector<ImeCustomPhrase> phrases;
    std::ifstream ifs(custom_phrases_path());
    if (!ifs.is_open()) return phrases;
    std::string line;
    while (std::getline(ifs, line)) {
        std::string trimmed = trim_copy(line);
        if (trimmed.empty() || trimmed[0] == '#') continue;
        const auto t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const auto t2 = line.find('\t', t1 + 1);
        ImeCustomPhrase p;
        p.word = trim_copy(line.substr(0, t1));
        p.pinyin = (t2 == std::string::npos) ? trim_copy(line.substr(t1 + 1)) : trim_copy(line.substr(t1 + 1, t2 - t1 - 1));
        if (p.word.empty() || p.pinyin.empty()) continue;
        if (t2 != std::string::npos) {
            std::string fstr = trim_copy(line.substr(t2 + 1));
            std::uint32_t val = 50000;
            const auto parsed = std::from_chars(fstr.data(), fstr.data() + fstr.size(), val);
            if (parsed.ec == std::errc{} && val > 0) p.frequency = val;
        }
        phrases.push_back(std::move(p));
    }
    return phrases;
}

bool save_custom_phrases(const std::vector<ImeCustomPhrase> &phrases, std::string &error) {
    std::string out = "# SpinelOS Custom IME Phrases v1\n";
    for (const auto &p : phrases) {
        out += sanitize_tsv_field(p.word) + "\t" + sanitize_tsv_field(p.pinyin) + "\t" +
               std::to_string(std::clamp<std::uint32_t>(p.frequency, 1, 100000000u)) + "\n";
    }
    return atomic_write_text(custom_phrases_path(), out, error);
}

void notify_daemon_reload(const std::string &path) {
    const auto st = spinel::ime::query_native_input();
    if (!st.running) return;
    std::string reload_err;
    spinel::ime::reload_native_dictionary(path, reload_err);
}

}  // namespace

ImeDictState load_ime_dict_state() {
    ImeDictState state;
    const auto native = spinel::ime::query_native_input();
    state.dictionary_entries = native.dictionary_entries;
    state.personal_entries = native.personal_entries;
    std::error_code ec;
    state.using_merged = fs::is_regular_file(merged_dict_path(), ec) && !ec &&
                         fs::file_size(merged_dict_path(), ec) > 0 && !ec;
    state.packs = read_manifest();
    state.custom_phrases = read_custom_phrases();
    return state;
}

bool rebuild_user_ime_dictionary(std::string &error) {
    const std::string base_dict = find_base_system_dict();
    if (base_dict.empty()) {
        error = "未找到系统基础词库 system.spindict";
        return false;
    }

    std::vector<std::string> extras;
    std::error_code ec;
    for (const auto &pack : read_manifest()) {
        if (!pack.enabled) continue;
        const fs::path p = packs_dir() / (pack.id + ".tsv");
        if (fs::is_regular_file(p, ec) && !ec && fs::file_size(p, ec) > 0 && !ec) {
            extras.push_back(p.string());
        }
    }
    const auto phrases = read_custom_phrases();
    if (!phrases.empty() && fs::is_regular_file(custom_phrases_path(), ec) && !ec) {
        extras.push_back(custom_phrases_path().string());
    }

    if (extras.empty()) {
        if (fs::exists(merged_dict_path(), ec)) fs::remove(merged_dict_path(), ec);
        notify_daemon_reload(base_dict);
        return true;
    }

    const std::string query_bin = find_ime_query_binary();
    if (query_bin.empty()) {
        error = "未找到词库编译工具 spinel-ime-query";
        return false;
    }

    fs::create_directories(dict_root_dir(), ec);
    if (ec) {
        error = "无法创建词库目录: " + ec.message();
        return false;
    }
    const fs::path tmp_out = merged_dict_path().string() + ".tmp";
    std::vector<std::string> args = {query_bin, "--binary", base_dict};
    for (const auto &ex : extras) {
        args.push_back("--dictionary");
        args.push_back(ex);
    }
    args.push_back("--compile");
    args.push_back(tmp_out.string());

    std::string out;
    int exit_code = -1;
    if (!run_argv_capture(args, out, exit_code) || exit_code != 0) {
        fs::remove(tmp_out, ec);
        std::string msg = trim_copy(out);
        error = msg.empty() ? "编译合并词库失败" : ("编译合并词库失败: " + msg);
        return false;
    }
    fs::rename(tmp_out, merged_dict_path(), ec);
    if (ec) {
        fs::remove(tmp_out, ec);
        error = "更新合并词库失败: " + ec.message();
        return false;
    }
    notify_daemon_reload(merged_dict_path().string());
    return true;
}

bool import_ime_dict_pack(const std::string &src_path,
                          std::string &summary_out,
                          std::string &error) {
    std::lock_guard<std::mutex> lock(dict_mutex());
    if (src_path.empty()) {
        error = "未选择词库文件";
        return false;
    }
    const std::string query_bin = find_ime_query_binary();
    if (query_bin.empty()) {
        error = "未找到词库导入工具 spinel-ime-query";
        return false;
    }
    std::error_code ec;
    fs::create_directories(packs_dir(), ec);
    if (ec) {
        error = "无法创建扩展词库目录: " + ec.message();
        return false;
    }

    std::string id = generate_pack_id();
    while (fs::exists(packs_dir() / (id + ".tsv"), ec)) {
        id += "x";
    }
    const fs::path dst = packs_dir() / (id + ".tsv");
    std::string out;
    int exit_code = -1;
    const bool ran = run_argv_capture({query_bin, "--import-pack", src_path, "--output", dst.string()}, out, exit_code);
    if (!ran || exit_code != 0) {
        fs::remove(dst, ec);
        std::string msg = trim_copy(out);
        error = msg.empty() ? "导入词库失败，请确认文件格式有效" : msg;
        return false;
    }

    // Expected stdout: OK\t<imported>\t<skipped>\t<format>\t<title>
    std::string first_line;
    std::istringstream iss(out);
    while (std::getline(iss, first_line)) {
        if (first_line.rfind("OK\t", 0) == 0) break;
    }
    std::vector<std::string> cols;
    std::stringstream ss(first_line);
    std::string col;
    while (std::getline(ss, col, '\t')) cols.push_back(col);
    if (cols.size() < 4 || cols[0] != "OK") {
        fs::remove(dst, ec);
        error = "词库导入输出异常";
        return false;
    }

    std::uint64_t imported = 0;
    std::uint64_t skipped = 0;
    std::from_chars(cols[1].data(), cols[1].data() + cols[1].size(), imported);
    std::from_chars(cols[2].data(), cols[2].data() + cols[2].size(), skipped);
    std::string format = cols[3];
    std::string title = (cols.size() >= 5 && !trim_copy(cols[4]).empty())
        ? sanitize_tsv_field(cols[4])
        : fs::path(src_path).stem().string();

    auto packs = read_manifest();
    packs.push_back({id, title, format, true, imported, current_timestamp_str()});
    if (!save_manifest(packs, error)) {
        fs::remove(dst, ec);
        return false;
    }

    if (!rebuild_user_ime_dictionary(error)) {
        packs.pop_back();
        std::string ignored;
        save_manifest(packs, ignored);
        fs::remove(dst, ec);
        return false;
    }

    summary_out = "已导入「" + title + "」（" + std::to_string(imported) + " 条" +
                  (skipped > 0 ? ("，跳过 " + std::to_string(skipped) + " 条无效行") : "") + "）并热加载生效。";
    return true;
}

bool toggle_ime_dict_pack(const std::string &id, bool enabled, std::string &error) {
    std::lock_guard<std::mutex> lock(dict_mutex());
    if (!is_safe_pack_id(id)) {
        error = "无效的词库标识";
        return false;
    }
    auto packs = read_manifest();
    auto it = std::find_if(packs.begin(), packs.end(), [&](const ImeDictPackInfo &p) { return p.id == id; });
    if (it == packs.end()) {
        error = "未找到指定的扩展词库";
        return false;
    }
    const bool prev = it->enabled;
    it->enabled = enabled;
    if (!save_manifest(packs, error)) return false;
    if (!rebuild_user_ime_dictionary(error)) {
        it->enabled = prev;
        std::string ignored;
        save_manifest(packs, ignored);
        return false;
    }
    return true;
}

bool remove_ime_dict_pack(const std::string &id, std::string &error) {
    std::lock_guard<std::mutex> lock(dict_mutex());
    if (!is_safe_pack_id(id)) {
        error = "无效的词库标识";
        return false;
    }
    auto packs = read_manifest();
    auto it = std::find_if(packs.begin(), packs.end(), [&](const ImeDictPackInfo &p) { return p.id == id; });
    if (it == packs.end()) {
        error = "未找到指定的扩展词库";
        return false;
    }
    packs.erase(it);
    if (!save_manifest(packs, error)) return false;
    std::error_code ec;
    fs::remove(packs_dir() / (id + ".tsv"), ec);
    return rebuild_user_ime_dictionary(error);
}

bool upsert_ime_custom_phrase(const std::string &word_raw,
                              const std::string &pinyin_raw,
                              std::uint32_t frequency,
                              std::string &error) {
    std::lock_guard<std::mutex> lock(dict_mutex());
    const std::string word = sanitize_tsv_field(word_raw);
    if (!valid_utf8_no_ctrl(word)) {
        error = "词条内容不能为空或包含控制字符";
        return false;
    }
    bool py_ok = false;
    const std::string pinyin = normalize_phrase_pinyin(pinyin_raw, py_ok);
    if (!py_ok) {
        error = "拼音格式无效，请使用空格分隔的拼音音节（例如：zi ding yi）";
        return false;
    }
    const std::uint32_t clamped = std::clamp<std::uint32_t>(frequency == 0 ? 50000u : frequency, 1u, 100000000u);

    auto phrases = read_custom_phrases();
    auto backup = phrases;
    auto it = std::find_if(phrases.begin(), phrases.end(), [&](const ImeCustomPhrase &p) {
        return p.word == word && p.pinyin == pinyin;
    });
    if (it != phrases.end()) {
        it->frequency = clamped;
    } else {
        phrases.push_back({word, pinyin, clamped});
    }
    if (!save_custom_phrases(phrases, error)) return false;
    if (!rebuild_user_ime_dictionary(error)) {
        std::string ignored;
        save_custom_phrases(backup, ignored);
        return false;
    }
    return true;
}

bool remove_ime_custom_phrase(const std::string &word_raw,
                              const std::string &pinyin_raw,
                              std::string &error) {
    std::lock_guard<std::mutex> lock(dict_mutex());
    const std::string word = sanitize_tsv_field(word_raw);
    bool py_ok = false;
    const std::string norm_py = normalize_phrase_pinyin(pinyin_raw, py_ok);
    const std::string pinyin = py_ok ? norm_py : sanitize_tsv_field(pinyin_raw);

    auto phrases = read_custom_phrases();
    auto backup = phrases;
    auto it = std::remove_if(phrases.begin(), phrases.end(), [&](const ImeCustomPhrase &p) {
        return p.word == word && p.pinyin == pinyin;
    });
    if (it == phrases.end()) {
        error = "未找到指定的自定义短语";
        return false;
    }
    phrases.erase(it, phrases.end());
    if (!save_custom_phrases(phrases, error)) return false;
    if (!rebuild_user_ime_dictionary(error)) {
        std::string ignored;
        save_custom_phrases(backup, ignored);
        return false;
    }
    return true;
}

bool clear_ime_personal_learning(std::string &error) {
    if (!spinel::ime::clear_native_personal_learning(error)) {
        if (error.empty()) error = "无法清空个人学习记录，请确认输入法正在运行";
        return false;
    }
    return true;
}

void push_ime_dict_state(AppState *state) {
    if (!state || !state->settings_view) return;
    const ImeDictState st = load_ime_dict_state();
    std::ostringstream js;
    js << "window.__spinelImeDictState?.({dictionary_entries:" << st.dictionary_entries
       << ",personal_entries:" << st.personal_entries
       << ",using_merged:" << (st.using_merged ? "true" : "false")
       << ",packs:[";
    for (std::size_t i = 0; i < st.packs.size(); ++i) {
        if (i > 0) js << ',';
        const auto &p = st.packs[i];
        js << "{id:\"" << json_escape(p.id)
           << "\",name:\"" << json_escape(p.name)
           << "\",format:\"" << json_escape(p.format)
           << "\",enabled:" << (p.enabled ? "true" : "false")
           << ",entries:" << p.entries
           << ",added_at:\"" << json_escape(p.added_at) << "\"}";
    }
    js << "],custom_phrases:[";
    for (std::size_t i = 0; i < st.custom_phrases.size(); ++i) {
        if (i > 0) js << ',';
        const auto &c = st.custom_phrases[i];
        js << "{word:\"" << json_escape(c.word)
           << "\",pinyin:\"" << json_escape(c.pinyin)
           << "\",frequency:" << c.frequency << '}';
    }
    js << "]});";
    eval_js(state->settings_view, js.str());
    push_ime_state(state);
}
