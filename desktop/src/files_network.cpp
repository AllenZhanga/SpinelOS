#include "files_network.hpp"
#include "common.hpp"
#include "files_ops.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace spinel::files {
namespace {

std::string sanitize_tsv_field(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\t' || c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(static_cast<char>(c));
    }
    return trim_copy(out);
}

std::string extract_scheme(const std::string &uri) {
    auto pos = uri.find("://");
    if (pos == std::string::npos || pos == 0) return {};
    return to_lower_copy(uri.substr(0, pos));
}

std::string extract_authority_and_path(const std::string &uri, std::string &out_host, std::string &out_path) {
    auto pos = uri.find("://");
    if (pos == std::string::npos) return {};
    std::string rest = uri.substr(pos + 3);
    auto slash = rest.find('/');
    std::string auth = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    out_path = (slash == std::string::npos) ? std::string{} : rest.substr(slash);

    auto at = auth.rfind('@');
    std::string hostport = (at == std::string::npos) ? auth : auth.substr(at + 1);
    if (!hostport.empty() && hostport.front() == '[') {
        auto rb = hostport.find(']');
        out_host = (rb == std::string::npos) ? hostport : hostport.substr(1, rb - 1);
    } else {
        auto colon = hostport.rfind(':');
        out_host = (colon == std::string::npos) ? hostport : hostport.substr(0, colon);
    }
    return auth;
}

std::string url_decode_simple(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            int hi = std::isdigit(static_cast<unsigned char>(s[i + 1]))
                ? (s[i + 1] - '0') : (std::tolower(static_cast<unsigned char>(s[i + 1])) - 'a' + 10);
            int lo = std::isdigit(static_cast<unsigned char>(s[i + 2]))
                ? (s[i + 2] - '0') : (std::tolower(static_cast<unsigned char>(s[i + 2])) - 'a' + 10);
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

}  // namespace

bool is_supported_network_uri(const std::string &uri) {
    std::string s = trim_copy(uri);
    if (s.empty() || s.size() > 1024) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f || std::isspace(c)) return false;
    }
    std::string scheme = extract_scheme(s);
    if (scheme != "smb" && scheme != "sftp" && scheme != "ssh" &&
        scheme != "nfs" && scheme != "dav" && scheme != "davs") {
        return false;
    }
    std::string host;
    std::string path;
    extract_authority_and_path(s, host, path);
    if (host.empty()) return false;
    for (unsigned char c : host) {
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == ':')) return false;
    }
    return true;
}

std::string normalize_network_uri(const std::string &raw) {
    std::string s = trim_copy(raw);
    if (!is_supported_network_uri(s)) return {};
    auto pos = s.find("://");
    std::string scheme = to_lower_copy(s.substr(0, pos));
    if (scheme == "ssh") scheme = "sftp";
    std::string normalized = scheme + "://" + s.substr(pos + 3);
    while (normalized.size() > scheme.size() + 3 && normalized.back() == '/') {
        // Keep a single trailing slash only if path is literally "/"
        auto slash_after_auth = normalized.find('/', scheme.size() + 3);
        if (slash_after_auth == normalized.size() - 1) {
            normalized.pop_back();
            break;
        }
        normalized.pop_back();
    }
    return normalized;
}

std::string derive_network_label(const std::string &uri) {
    std::string norm = normalize_network_uri(uri);
    if (norm.empty()) return trim_copy(uri);
    std::string scheme = extract_scheme(norm);
    std::string host;
    std::string path;
    extract_authority_and_path(norm, host, path);

    std::string clean_path = path;
    while (!clean_path.empty() && clean_path.front() == '/') clean_path.erase(clean_path.begin());
    while (!clean_path.empty() && clean_path.back() == '/') clean_path.pop_back();

    if (scheme == "smb") {
        if (!clean_path.empty()) {
            auto slash = clean_path.find('/');
            std::string share = (slash == std::string::npos) ? clean_path : clean_path.substr(0, slash);
            return share + " @ " + host;
        }
        return host + " (SMB)";
    }
    if (scheme == "sftp") {
        return host + " (SFTP)";
    }
    std::string upper = scheme;
    for (char &c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (!clean_path.empty()) return clean_path + " @ " + host;
    return host + " (" + upper + ")";
}

std::optional<GvfsMountInfo> parse_gvfs_mount_entry(const fs::path &entry_path) {
    std::string name = entry_path.filename().string();
    auto colon = name.find(':');
    if (colon == std::string::npos || colon == 0) return std::nullopt;

    std::string kind = to_lower_copy(name.substr(0, colon));
    std::string kv_str = name.substr(colon + 1);

    std::string host;
    std::string server;
    std::string share;
    std::string user;
    std::string port;
    std::string prefix;

    std::stringstream ss(kv_str);
    std::string pair;
    while (std::getline(ss, pair, ',')) {
        auto eq = pair.find('=');
        if (eq == std::string::npos) continue;
        std::string k = to_lower_copy(pair.substr(0, eq));
        std::string v = url_decode_simple(pair.substr(eq + 1));
        if (k == "host") host = v;
        else if (k == "server") server = v;
        else if (k == "share") share = v;
        else if (k == "user") user = v;
        else if (k == "port") port = v;
        else if (k == "prefix") prefix = v;
    }

    GvfsMountInfo info;
    info.mount_path = entry_path;

    if (kind == "smb-share") {
        if (server.empty()) return std::nullopt;
        info.protocol = "smb";
        info.uri = "smb://";
        if (!user.empty()) info.uri += user + "@";
        info.uri += server;
        if (!port.empty()) info.uri += ":" + port;
        if (!share.empty()) info.uri += "/" + share;
        info.label = !share.empty() ? (share + " @ " + server) : (server + " (SMB)");
        return info;
    }
    if (kind == "sftp") {
        if (host.empty()) return std::nullopt;
        info.protocol = "sftp";
        info.uri = "sftp://";
        if (!user.empty()) info.uri += user + "@";
        info.uri += host;
        if (!port.empty()) info.uri += ":" + port;
        info.label = (!user.empty() ? (user + "@" + host) : host) + " (SFTP)";
        return info;
    }
    if (kind == "dav" || kind == "davs") {
        if (host.empty()) return std::nullopt;
        info.protocol = kind;
        info.uri = kind + "://";
        if (!user.empty()) info.uri += user + "@";
        info.uri += host;
        if (!port.empty()) info.uri += ":" + port;
        if (!prefix.empty()) {
            if (prefix.front() != '/') info.uri += "/";
            info.uri += prefix;
        }
        info.label = host + " (WebDAV)";
        return info;
    }
    if (kind == "nfs") {
        if (host.empty()) return std::nullopt;
        info.protocol = "nfs";
        info.uri = "nfs://" + host;
        if (!prefix.empty()) info.uri += prefix;
        info.label = host + " (NFS)";
        return info;
    }
    return std::nullopt;
}

std::vector<GvfsMountInfo> scan_active_gvfs_mounts(const fs::path &gvfs_dir) {
    std::vector<GvfsMountInfo> out;
    fs::path root = gvfs_dir;
    if (root.empty()) {
        const char *rt = std::getenv("XDG_RUNTIME_DIR");
        if (!rt || !*rt) return out;
        root = fs::path(rt) / "gvfs";
    }
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return out;

    for (const auto &entry : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
        if (!entry.is_directory(ec)) continue;
        auto parsed = parse_gvfs_mount_entry(entry.path());
        if (parsed) out.push_back(std::move(*parsed));
    }
    std::sort(out.begin(), out.end(), [](const GvfsMountInfo &a, const GvfsMountInfo &b) {
        return a.label < b.label;
    });
    return out;
}

fs::path network_bookmarks_file() {
    return fs::path(home_dir()) / ".config/spinelos/network_bookmarks.tsv";
}

std::vector<NetworkBookmark> load_network_bookmarks(const fs::path &file) {
    std::vector<NetworkBookmark> out;
    fs::path path = file.empty() ? network_bookmarks_file() : file;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return out;

    std::set<std::string> seen;
    std::string line;
    while (std::getline(ifs, line)) {
        line = trim_copy(line);
        if (line.empty() || line.front() == '#') continue;
        auto tab = line.find('\t');
        std::string label;
        std::string raw_uri;
        if (tab == std::string::npos) {
            raw_uri = line;
        } else {
            label = sanitize_tsv_field(line.substr(0, tab));
            raw_uri = line.substr(tab + 1);
        }
        std::string norm = normalize_network_uri(raw_uri);
        if (norm.empty() || !seen.insert(norm).second) continue;
        if (label.empty()) label = derive_network_label(norm);
        out.push_back({label, norm});
    }
    return out;
}

bool save_network_bookmarks(const std::vector<NetworkBookmark> &items, const fs::path &file) {
    fs::path path = file.empty() ? network_bookmarks_file() : file;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    fs::path tmp = path;
    tmp += ".tmp";
    std::ofstream ofs(tmp, std::ios::trunc);
    if (!ofs.is_open()) return false;
    for (const auto &it : items) {
        std::string norm = normalize_network_uri(it.uri);
        if (norm.empty()) continue;
        std::string lbl = sanitize_tsv_field(it.label);
        if (lbl.empty()) lbl = derive_network_label(norm);
        ofs << lbl << '\t' << norm << '\n';
    }
    ofs.close();
    if (!ofs) return false;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool upsert_network_bookmark(const std::string &label, const std::string &uri, const fs::path &file) {
    std::string norm = normalize_network_uri(uri);
    if (norm.empty()) return false;
    auto items = load_network_bookmarks(file);
    std::string clean_label = sanitize_tsv_field(label);
    if (clean_label.empty()) clean_label = derive_network_label(norm);
    bool updated = false;
    for (auto &it : items) {
        if (it.uri == norm) {
            it.label = clean_label;
            updated = true;
            break;
        }
    }
    if (!updated) items.push_back({clean_label, norm});
    return save_network_bookmarks(items, file);
}

bool remove_network_bookmark(const std::string &uri, const fs::path &file) {
    std::string norm = normalize_network_uri(uri);
    if (norm.empty()) return false;
    auto items = load_network_bookmarks(file);
    auto before = items.size();
    items.erase(std::remove_if(items.begin(), items.end(), [&](const NetworkBookmark &b) {
        return b.uri == norm;
    }), items.end());
    if (items.size() == before) return false;
    return save_network_bookmarks(items, file);
}

}  // namespace spinel::files
