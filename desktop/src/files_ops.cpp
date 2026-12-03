#include "files_ops.hpp"
#include "common.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <ios>
#include <set>
#include <sstream>
#include <unordered_set>

namespace fs = std::filesystem;

namespace spinel::files {

std::string to_lower_copy(std::string s) {
    for (char &ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string format_size(std::uintmax_t bytes) {
    const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(bytes);
    int idx = 0;
    while (v >= 1024.0 && idx < 4) {
        v /= 1024.0;
        ++idx;
    }
    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    oss.precision(idx == 0 ? 0 : 1);
    oss << v << " " << units[idx];
    return oss.str();
}

std::string format_time(std::time_t t) {
    if (t <= 0) return "-";
    std::tm tm_val{};
    localtime_r(&t, &tm_val);
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_val);
    return buf;
}

std::string format_perms(fs::perms p) {
    auto bit = [&](fs::perms f, char c) { return (p & f) != fs::perms::none ? c : '-'; };
    std::string s;
    s += bit(fs::perms::owner_read, 'r');
    s += bit(fs::perms::owner_write, 'w');
    s += bit(fs::perms::owner_exec, 'x');
    s += bit(fs::perms::group_read, 'r');
    s += bit(fs::perms::group_write, 'w');
    s += bit(fs::perms::group_exec, 'x');
    s += bit(fs::perms::others_read, 'r');
    s += bit(fs::perms::others_write, 'w');
    s += bit(fs::perms::others_exec, 'x');
    return s;
}

bool is_archive_file(const fs::path &p) {
    std::string name = to_lower_copy(p.filename().string());
    static const char *exts[] = {
        ".tar.gz", ".tar.xz", ".tar.bz2", ".tar.zst", ".tar.lz4",
        ".tgz", ".txz", ".tbz2", ".tzst", ".tlz", ".tar",
        ".zip", ".7z", ".rar", ".iso", ".deb", ".cab", ".jar", ".whl", ".cpio"
    };
    for (const char *ext : exts) {
        std::string e(ext);
        if (name.size() > e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0) {
            return true;
        }
    }
    return false;
}

std::string strip_archive_ext(const std::string &fname) {
    std::string lower = to_lower_copy(fname);
    for (const char *multi : {".tar.gz", ".tar.xz", ".tar.bz2", ".tar.zst", ".tar.lz4"}) {
        std::string e(multi);
        if (lower.size() > e.size() && lower.compare(lower.size() - e.size(), e.size(), e) == 0) {
            return fname.substr(0, fname.size() - e.size());
        }
    }
    auto dot = fname.rfind('.');
    if (dot != std::string::npos && dot > 0) return fname.substr(0, dot);
    return fname + "_extracted";
}

bool is_script_or_appimage(const fs::path &p) {
    std::string ext = to_lower_copy(p.extension().string());
    return ext == ".sh" || ext == ".appimage" || ext == ".run" || ext == ".bin";
}

bool is_image_file(const fs::path &p) {
    std::string ext = to_lower_copy(p.extension().string());
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" ||
           ext == ".bmp" || ext == ".gif" || ext == ".svg" || ext == ".ico" ||
           ext == ".avif" || ext == ".tif" || ext == ".tiff";
}

bool is_text_previewable_file(const fs::path &p) {
    std::string name = to_lower_copy(p.filename().string());
    static const char *names[] = {
        "readme", "license", "copying", "changelog", "authors", "makefile",
        "cmakelists.txt", "dockerfile", "pkgbuild", "meson.build", ".gitignore",
        ".bashrc", ".zshrc", ".profile", ".bash_profile"
    };
    for (const char *n : names) {
        if (name == n) return true;
    }
    std::string ext = to_lower_copy(p.extension().string());
    static const char *exts[] = {
        ".txt", ".md", ".markdown", ".json", ".jsonc", ".yaml", ".yml", ".toml",
        ".ini", ".conf", ".cfg", ".log", ".csv", ".tsv", ".xml", ".html", ".htm",
        ".css", ".scss", ".js", ".mjs", ".cjs", ".ts", ".tsx", ".jsx", ".py",
        ".sh", ".bash", ".zsh", ".fish", ".c", ".cc", ".cpp", ".cxx", ".h",
        ".hh", ".hpp", ".rs", ".go", ".java", ".kt", ".lua", ".sql", ".cmake",
        ".desktop", ".service", ".timer", ".rules", ".env", ".diff", ".patch",
        ".trashinfo"
    };
    for (const char *e : exts) {
        if (ext == e) return true;
    }
    return false;
}

std::string read_text_preview(const fs::path &p,
                              std::size_t max_bytes,
                              bool &out_truncated,
                              bool &out_is_binary) {
    out_truncated = false;
    out_is_binary = false;
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return "";

    std::string raw(max_bytes + 1, '\0');
    ifs.read(&raw[0], static_cast<std::streamsize>(max_bytes + 1));
    std::size_t n = static_cast<std::size_t>(ifs.gcount());
    if (n > max_bytes) {
        out_truncated = true;
        n = max_bytes;
    }
    raw.resize(n);

    std::size_t ctrl_bad = 0;
    for (unsigned char ch : raw) {
        if (ch == 0) {
            out_is_binary = true;
            return "";
        }
        if (ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t') {
            ++ctrl_bad;
        }
    }
    if (!raw.empty() && ctrl_bad * 10 > raw.size()) {
        out_is_binary = true;
        return "";
    }

    // Drop any incomplete trailing multi-byte UTF-8 sequence when truncated.
    if (out_truncated && !raw.empty()) {
        std::size_t tail = raw.size();
        while (tail > 0 && (static_cast<unsigned char>(raw[tail - 1]) & 0xC0) == 0x80) {
            --tail;
        }
        if (tail > 0 && (static_cast<unsigned char>(raw[tail - 1]) & 0xC0) == 0xC0) {
            unsigned char lead = static_cast<unsigned char>(raw[tail - 1]);
            std::size_t expected = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : 2;
            if (raw.size() - (tail - 1) < expected) {
                raw.resize(tail - 1);
            }
        }
    }

    // Sanitize invalid UTF-8 sequences so GTK labels/text buffers stay valid.
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        unsigned char b = static_cast<unsigned char>(raw[i]);
        if (b < 0x80) {
            out.push_back(static_cast<char>(b));
            ++i;
            continue;
        }
        std::size_t len = 0;
        if ((b & 0xE0) == 0xC0 && b >= 0xC2) len = 2;
        else if ((b & 0xF0) == 0xE0) len = 3;
        else if ((b & 0xF8) == 0xF0 && b <= 0xF4) len = 4;
        bool valid = (len > 0 && i + len <= raw.size());
        for (std::size_t j = 1; valid && j < len; ++j) {
            if ((static_cast<unsigned char>(raw[i + j]) & 0xC0) != 0x80) valid = false;
        }
        if (valid) {
            out.append(raw, i, len);
            i += len;
        } else {
            out.push_back('?');
            ++i;
        }
    }
    return out;
}

std::string encode_drag_paths(const std::vector<fs::path> &paths) {
    if (paths.empty()) return "";
    std::string out = "spinel/paths\n";
    for (const auto &p : paths) {
        if (p.empty()) continue;
        std::string s = p.string();
        if (s.find('\n') != std::string::npos || s.find('\r') != std::string::npos) continue;
        out += s;
        out.push_back('\n');
    }
    return out;
}

std::vector<fs::path> decode_drag_paths(const std::string &payload) {
    std::vector<fs::path> out;
    auto lines = split_lines(payload);
    if (lines.empty()) return out;
    std::size_t start = 0;
    if (trim_copy(lines[0]) == "spinel/paths") {
        start = 1;
    }
    for (std::size_t i = start; i < lines.size(); ++i) {
        std::string line = trim_copy(lines[i]);
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("file://", 0) == 0) {
            std::string decoded;
            std::string raw = line.substr(7);
            for (std::size_t j = 0; j < raw.size(); ++j) {
                if (raw[j] == '%' && j + 2 < raw.size() &&
                    std::isxdigit(static_cast<unsigned char>(raw[j + 1])) &&
                    std::isxdigit(static_cast<unsigned char>(raw[j + 2]))) {
                    int val = std::stoi(raw.substr(j + 1, 2), nullptr, 16);
                    decoded.push_back(static_cast<char>(val));
                    j += 2;
                } else {
                    decoded.push_back(raw[j]);
                }
            }
            line = std::move(decoded);
        }
        fs::path p(line);
        if (p.is_absolute()) out.push_back(p);
    }
    return out;
}

bool is_same_or_subpath(const fs::path &candidate, const fs::path &base) {
    std::error_code ec;
    fs::path c = fs::weakly_canonical(candidate, ec);
    if (ec) c = candidate.lexically_normal();
    fs::path b = fs::weakly_canonical(base, ec);
    if (ec) b = base.lexically_normal();
    std::string cs = c.string();
    std::string bs = b.string();
    if (cs == bs) return true;
    if (bs == "/") return !cs.empty() && cs.front() == '/';
    return cs.size() > bs.size() && cs.compare(0, bs.size(), bs) == 0 && cs[bs.size()] == '/';
}


std::string sanitize_app_slug(const std::string &raw) {
    std::string out;
    for (char ch : to_lower_copy(raw)) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == '-') out += ch;
        else if (c == '_' || c == '.' || c == ' ') {
            if (!out.empty() && out.back() != '-') out += '-';
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.empty()) out = "custom-app";
    return out;
}

std::string guess_friendly_app_name(const fs::path &target) {
    std::string name = target.filename().string();
    std::string lower = to_lower_copy(name);
    for (const char *sfx : {".appimage", ".x86_64", ".amd64", ".sh", ".run", ".bin"}) {
        std::string s(sfx);
        if (lower.size() > s.size() && lower.compare(lower.size() - s.size(), s.size(), s) == 0) {
            name = name.substr(0, name.size() - s.size());
            lower = to_lower_copy(name);
        }
    }
    if (name.empty()) name = "Custom App";
    if (std::islower(static_cast<unsigned char>(name[0]))) {
        name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
    }
    return name;
}

std::string sanitize_url_scheme(const std::string &raw) {
    std::string s = trim_copy(to_lower_copy(raw));
    auto colon = s.find("://");
    if (colon != std::string::npos) s = s.substr(0, colon);
    std::string out;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == '+' || c == '-' || c == '.') out += ch;
    }
    return out;
}

std::vector<std::string> parse_url_schemes_input(const std::string &raw) {
    std::vector<std::string> schemes;
    std::string tok;
    auto flush_tok = [&]() {
        std::string s = sanitize_url_scheme(tok);
        tok.clear();
        if (s.empty() || s.size() > 40) return;
        if (!std::isalpha(static_cast<unsigned char>(s.front()))) return;
        if (s == "http" || s == "https" || s == "file" || s == "about") return;
        if (std::find(schemes.begin(), schemes.end(), s) == schemes.end()) {
            schemes.push_back(std::move(s));
        }
    };
    for (char ch : raw) {
        if (ch == ',' || ch == ';' || std::isspace(static_cast<unsigned char>(ch))) {
            flush_tok();
        } else {
            tok.push_back(ch);
        }
    }
    flush_tok();
    return schemes;
}

bool read_asar_entry_bytes(const fs::path &asar_path,
                           const std::vector<std::string> &candidate_keys,
                           size_t max_bytes,
                           std::string &matched_key,
                           std::string &out_bytes) {
    matched_key.clear();
    out_bytes.clear();
    std::ifstream ifs(asar_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    std::streamsize total_sz = ifs.tellg();
    if (total_sz < 32) return false;
    ifs.seekg(0, std::ios::beg);

    uint8_t hdr[16]{};
    if (!ifs.read(reinterpret_cast<char *>(hdr), 16)) return false;
    auto u32le = [](const uint8_t *p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    };
    uint32_t pickle_sz = u32le(hdr + 4);
    uint32_t jlen = u32le(hdr + 12);
    if (jlen == 0 || jlen > 4u * 1024u * 1024u || 8ULL + pickle_sz > static_cast<uint64_t>(total_sz)) {
        return false;
    }

    std::string jstr(jlen, '\0');
    if (!ifs.read(&jstr[0], jlen)) return false;
    uint64_t base_offset = 8ULL + pickle_sz;

    for (const auto &raw_key : candidate_keys) {
        std::string pat = "\"" + raw_key + "\":{";
        size_t pos = jstr.find(pat);
        if (pos == std::string::npos) continue;
        size_t obj_start = jstr.find('{', pos);
        size_t obj_end = (obj_start != std::string::npos) ? jstr.find('}', obj_start) : std::string::npos;
        if (obj_start == std::string::npos || obj_end == std::string::npos) continue;
        std::string sub = jstr.substr(obj_start, obj_end - obj_start + 1);

        auto find_uint = [&](const char *field, uint64_t &out_val) -> bool {
            size_t fp = sub.find(field);
            if (fp == std::string::npos) return false;
            fp = sub.find(':', fp);
            if (fp == std::string::npos) return false;
            ++fp;
            while (fp < sub.size() && (sub[fp] == ' ' || sub[fp] == '"')) ++fp;
            if (fp >= sub.size() || !std::isdigit(static_cast<unsigned char>(sub[fp]))) return false;
            out_val = std::strtoull(sub.c_str() + fp, nullptr, 10);
            return true;
        };

        uint64_t sz = 0, off = 0;
        if (!find_uint("\"size\"", sz) || !find_uint("\"offset\"", off)) continue;
        if (sz == 0 || sz > max_bytes || base_offset + off + sz > static_cast<uint64_t>(total_sz)) continue;

        out_bytes.assign(static_cast<size_t>(sz), '\0');
        ifs.seekg(static_cast<std::streamoff>(base_offset + off), std::ios::beg);
        if (!ifs.read(&out_bytes[0], static_cast<std::streamsize>(sz))) {
            out_bytes.clear();
            continue;
        }
        matched_key = raw_key;
        return true;
    }
    return false;
}

namespace {

std::string extract_json_string_field_simple(const std::string &json, const char *key) {
    std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return "";
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '"') return "";
    ++pos;
    size_t end = json.find('"', pos);
    if (end == std::string::npos) return "";
    return json.substr(pos, end - pos);
}

void collect_schemes_from_electron_meta(const std::string &product_json,
                                        const std::string &package_json,
                                        std::vector<std::string> &out) {
    auto add_candidate = [&](const std::string &raw) {
        for (const auto &s : parse_url_schemes_input(raw)) {
            if (std::find(out.begin(), out.end(), s) == out.end()) {
                out.push_back(s);
            }
        }
    };
    if (!product_json.empty()) {
        add_candidate(extract_json_string_field_simple(product_json, "urlProtocol"));
    }
    if (!package_json.empty()) {
        size_t sp = package_json.find("\"schemes\"");
        if (sp != std::string::npos) {
            size_t lb = package_json.find('[', sp);
            size_t rb = (lb != std::string::npos) ? package_json.find(']', lb) : std::string::npos;
            if (lb != std::string::npos && rb != std::string::npos) {
                std::string arr = package_json.substr(lb + 1, rb - lb - 1);
                for (char &c : arr) {
                    if (c == '"' || c == '\'') c = ' ';
                }
                add_candidate(arr);
            }
        }
        if (out.empty()) {
            add_candidate(extract_json_string_field_simple(package_json, "name"));
        }
    }
}

std::string read_small_text_file(const fs::path &p, size_t max_bytes = 65536) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return "";
    std::string out(max_bytes, '\0');
    ifs.read(&out[0], static_cast<std::streamsize>(max_bytes));
    out.resize(static_cast<size_t>(ifs.gcount()));
    return out;
}

}  // namespace

std::vector<std::string> detect_app_url_schemes(const fs::path &exe_path) {
    std::vector<std::string> schemes;
    auto add_scheme = [&](const std::string &raw) {
        for (const auto &s : parse_url_schemes_input(raw)) {
            if (std::find(schemes.begin(), schemes.end(), s) == schemes.end()) {
                schemes.push_back(s);
            }
        }
    };

    std::error_code ec;
    fs::path dir = exe_path.parent_path();
    const std::vector<fs::path> desktop_dirs = {
        dir,
        dir / "share/applications",
        dir.parent_path() / "share/applications"
    };
    for (const auto &d : desktop_dirs) {
        if (!fs::is_directory(d, ec)) continue;
        for (const auto &ent : fs::directory_iterator(d, ec)) {
            if (!ent.is_regular_file(ec)) continue;
            if (to_lower_copy(ent.path().extension().string()) != ".desktop") continue;
            std::string txt = read_small_text_file(ent.path(), 32768);
            for (const auto &line : split_lines(txt)) {
                if (line.rfind("MimeType=", 0) != 0) continue;
                std::string vals = line.substr(9);
                size_t p = 0;
                while (true) {
                    size_t hit = vals.find("x-scheme-handler/", p);
                    if (hit == std::string::npos) break;
                    hit += 17;
                    size_t semi = vals.find(';', hit);
                    std::string s = (semi == std::string::npos) ? vals.substr(hit) : vals.substr(hit, semi - hit);
                    add_scheme(s);
                    p = (semi == std::string::npos) ? vals.size() : semi + 1;
                }
            }
        }
    }

    if (schemes.empty()) {
        std::string prod_txt = read_small_text_file(dir / "resources/app/product.json");
        std::string pkg_txt = read_small_text_file(dir / "resources/app/package.json");
        if (prod_txt.empty()) prod_txt = read_small_text_file(dir.parent_path() / "resources/app/product.json");
        if (pkg_txt.empty()) pkg_txt = read_small_text_file(dir.parent_path() / "resources/app/package.json");
        collect_schemes_from_electron_meta(prod_txt, pkg_txt, schemes);
    }

    if (schemes.empty()) {
        for (const fs::path &asar : {dir / "resources/app.asar", dir.parent_path() / "resources/app.asar"}) {
            if (!fs::is_regular_file(asar, ec)) continue;
            std::string matched, prod_txt, pkg_txt;
            read_asar_entry_bytes(asar, {"product.json"}, 65536, matched, prod_txt);
            read_asar_entry_bytes(asar, {"package.json"}, 65536, matched, pkg_txt);
            collect_schemes_from_electron_meta(prod_txt, pkg_txt, schemes);
            if (!schemes.empty()) break;
        }
    }
    return schemes;
}

std::string format_desktop_exec_path(const fs::path &exe_path) {
    std::string exe_str = exe_path.string();
    bool needs_quote = exe_str.empty();
    for (unsigned char ch : exe_str) {
        if (std::isspace(ch) || ch == '"' || ch == '\'' || ch == '\\' ||
            ch == '$' || ch == '`' || ch == '&' || ch == ';' ||
            ch == '<' || ch == '>' || ch == '~' || ch == '|' ||
            ch == '*' || ch == '?' || ch == '(' || ch == ')' || ch == '#') {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) return exe_str;

    std::string quoted = "\"";
    for (char ch : exe_str) {
        if (ch == '"' || ch == '\\' || ch == '$' || ch == '`') quoted += '\\';
        quoted += ch;
    }
    quoted += '"';
    return quoted;
}

std::string build_user_desktop_entry_content(const fs::path &exe_path,
                                             const std::string &app_name,
                                             const std::string &icon,
                                             const std::string &schemes_raw,
                                             bool in_terminal) {
    std::ostringstream oss;
    oss << "[Desktop Entry]\n"
        << "Name=" << app_name << "\n"
        << "Exec=" << format_desktop_exec_path(exe_path) << " %U\n"
        << "Path=" << exe_path.parent_path().string() << "\n"
        << "Icon=" << (icon.empty() ? "application-x-executable" : icon) << "\n"
        << "Terminal=" << (in_terminal ? "true" : "false") << "\n"
        << "Type=Application\n"
        << "Categories=Utility;Application;\n"
        << "StartupWMClass=" << app_name << "\n";
    auto schemes = parse_url_schemes_input(schemes_raw);
    if (!schemes.empty()) {
        oss << "MimeType=";
        for (const auto &s : schemes) {
            oss << "x-scheme-handler/" << s << ";";
        }
        oss << "\n";
    }
    return oss.str();
}

namespace {

std::string unescape_proc_mount_field(const std::string &raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size() &&
            raw[i + 1] >= '0' && raw[i + 1] <= '7' &&
            raw[i + 2] >= '0' && raw[i + 2] <= '7' &&
            raw[i + 3] >= '0' && raw[i + 3] <= '7') {
            int val = (raw[i + 1] - '0') * 64 + (raw[i + 2] - '0') * 8 + (raw[i + 3] - '0');
            out.push_back(static_cast<char>(val));
            i += 3;
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

bool is_ignored_fs_type(const std::string &fs_type) {
    static const char *kPseudoFs[] = {
        "proc", "sysfs", "devtmpfs", "devpts", "tmpfs", "securityfs", "cgroup", "cgroup2",
        "pstore", "efivarfs", "bpf", "configfs", "debugfs", "tracefs", "hugetlbfs", "mqueue",
        "fusectl", "overlay", "squashfs", "ramfs", "autofs", "binfmt_misc", "rpc_pipefs",
        "fuse.portal", "fuse.gvfsd-fuse", "nsfs", "selinuxfs"
    };
    for (const char *p : kPseudoFs) {
        if (fs_type == p) return true;
    }
    return false;
}

}  // namespace

std::vector<DiskVolumeInfo> parse_mounts_text(const std::string &mounts_text) {
    std::vector<DiskVolumeInfo> out;
    std::istringstream in(mounts_text);
    std::set<std::string> seen_mps;
    std::unordered_set<std::string> seen_devs;
    std::string line;
    std::string root_dev;

    struct RawEntry {
        std::string dev;
        std::string mp;
        std::string fs_type;
    };
    std::vector<RawEntry> rows;
    while (std::getline(in, line)) {
        std::istringstream iss(line);
        std::string dev, mp, fstype;
        if (!(iss >> dev >> mp >> fstype)) continue;
        mp = unescape_proc_mount_field(mp);
        dev = unescape_proc_mount_field(dev);
        if (is_ignored_fs_type(fstype)) continue;
        if (!seen_mps.insert(mp).second) continue;
        if (mp == "/") root_dev = dev;
        rows.push_back({std::move(dev), std::move(mp), std::move(fstype)});
    }

    for (const auto &r : rows) {
        const bool is_root = (r.mp == "/");
        const bool is_user_media = (r.mp.rfind("/run/media/", 0) == 0 || r.mp.rfind("/media/", 0) == 0 ||
                                    r.mp.rfind("/mnt/", 0) == 0);
        const bool is_boot = (r.mp == "/boot" || r.mp.rfind("/boot/", 0) == 0 || r.mp == "/efi");
        const bool is_internal_var = (r.mp.rfind("/var/", 0) == 0 || r.mp.rfind("/tmp", 0) == 0 ||
                                      r.mp.rfind("/run/user", 0) == 0 || r.mp.rfind("/proc", 0) == 0 ||
                                      r.mp.rfind("/sys", 0) == 0 || r.mp.rfind("/dev", 0) == 0 ||
                                      r.mp.rfind("/snap/", 0) == 0);
        if (is_boot || (is_internal_var && !is_user_media)) continue;

        const bool is_block = (r.dev.rfind("/dev/", 0) == 0);
        const bool is_net = (r.fs_type == "cifs" || r.fs_type == "nfs" || r.fs_type == "nfs4" ||
                             r.fs_type == "fuse.sshfs" || r.fs_type == "9p" || r.fs_type == "virtiofs");
        if (!is_root && !is_user_media && !is_block && !is_net) continue;

        // Avoid duplicate Btrfs subvolume cards sharing the same root block device unless explicitly in /mnt or media.
        if (!is_root && !is_user_media && r.dev == root_dev) continue;
        if (!is_root && !is_user_media && !seen_devs.insert(r.dev).second) continue;
        if (is_root) seen_devs.insert(r.dev);

        DiskVolumeInfo v;
        v.mount_path = fs::path(r.mp);
        v.device = r.dev;
        v.fs_type = r.fs_type;
        v.is_system = is_root;
        v.removable = (r.mp.rfind("/run/media/", 0) == 0 || r.mp.rfind("/media/", 0) == 0 ||
                       r.dev.rfind("/dev/sd", 0) == 0);
        if (is_root) {
            v.name = "系统盘";
        } else {
            std::string fn = v.mount_path.filename().string();
            v.name = fn.empty() ? r.mp : fn;
        }
        out.push_back(std::move(v));
    }

    std::sort(out.begin(), out.end(), [](const DiskVolumeInfo &a, const DiskVolumeInfo &b) {
        if (a.is_system != b.is_system) return a.is_system > b.is_system;
        if (a.removable != b.removable) return a.removable < b.removable;
        return to_lower_copy(a.name) < to_lower_copy(b.name);
    });
    return out;
}

std::vector<DiskVolumeInfo> list_disk_volumes() {
    std::ifstream ifs("/proc/mounts");
    if (!ifs.is_open()) return {};
    std::ostringstream buf;
    buf << ifs.rdbuf();
    auto vols = parse_mounts_text(buf.str());
    for (auto &v : vols) {
        std::error_code ec;
        fs::space_info sp = fs::space(v.mount_path, ec);
        if (!ec) {
            v.total_bytes = sp.capacity;
            v.free_bytes = sp.free;
            v.available_bytes = sp.available;
        }
    }
    return vols;
}

FileBadge classify_path_badge(const fs::path &path, bool is_dir, bool is_exec) {
    if (is_dir) return {"folder-symbolic", "sf-ico-dir"};
    std::string ext = to_lower_copy(path.extension().string());
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif" || ext == ".svg") {
        return {"image-x-generic-symbolic", "sf-ico-img"};
    }
    if (ext == ".mp4" || ext == ".mkv" || ext == ".webm" || ext == ".mov" || ext == ".avi") {
        return {"video-x-generic-symbolic", "sf-ico-vid"};
    }
    if (ext == ".mp3" || ext == ".flac" || ext == ".wav" || ext == ".ogg") {
        return {"audio-x-generic-symbolic", "sf-ico-aud"};
    }
    if (ext == ".zip" || ext == ".tar" || ext == ".gz" || ext == ".xz" || ext == ".zst" || ext == ".7z") {
        return {"package-x-generic-symbolic", "sf-ico-arc"};
    }
    if (ext == ".cpp" || ext == ".hpp" || ext == ".c" || ext == ".h" || ext == ".py" ||
        ext == ".js" || ext == ".ts" || ext == ".sh" || ext == ".json" || ext == ".md" ||
        ext == ".txt" || ext == ".conf" || ext == ".css" || ext == ".html") {
        return {"text-x-generic-symbolic", "sf-ico-code"};
    }
    if (is_exec || ext == ".appimage") {
        return {"application-x-executable-symbolic", "sf-ico-exec"};
    }
    return {"text-x-generic-symbolic", "sf-ico-file"};
}

}  // namespace spinel::files
