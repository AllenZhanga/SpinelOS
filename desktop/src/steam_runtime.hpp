#pragma once
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>
#include <optional>
#include <unistd.h>
#include <utility>

namespace spinel::steam {
namespace fs = std::filesystem;

inline bool parse_vdf_kv_line(const std::string &line, std::string &key, std::string &val) {
    std::vector<std::string> tokens;
    size_t i = 0;
    while (i < line.size()) {
        if (line[i] == '"') {
            ++i;
            std::string tok;
            while (i < line.size() && line[i] != '"') {
                if (line[i] == '\\' && i + 1 < line.size()) {
                    tok += line[i + 1];
                    i += 2;
                } else {
                    tok += line[i];
                    ++i;
                }
            }
            tokens.push_back(std::move(tok));
            if (i < line.size() && line[i] == '"') ++i;
        } else {
            ++i;
        }
    }
    if (tokens.size() >= 2) {
        key = tokens[0];
        val = tokens[1];
        return true;
    }
    return false;
}

inline std::vector<fs::path> discover_steam_roots(const std::string &h) {
    std::vector<fs::path> candidates = {
        fs::path(h) / ".local/share/Steam",
        fs::path(h) / ".steam/steam",
        fs::path(h) / ".var/app/com.valvesoftware.Steam/.local/share/Steam"
    };
    std::vector<fs::path> valid;
    std::set<std::string> seen;
    for (const auto &p : candidates) {
        std::error_code ec;
        if (fs::exists(p / "steamapps", ec)) {
            fs::path canon = fs::weakly_canonical(p, ec);
            std::string key = canon.empty() ? p.string() : canon.string();
            if (seen.insert(key).second) {
                valid.push_back(p);
            }
        }
    }
    return valid;
}

inline std::vector<fs::path> discover_library_folders(const std::vector<fs::path> &roots) {
    std::vector<fs::path> libs;
    std::set<std::string> seen;

    auto add_lib = [&](const fs::path &p) {
        std::error_code ec;
        if (!fs::exists(p / "steamapps", ec)) return;
        fs::path canon = fs::weakly_canonical(p, ec);
        std::string key = canon.empty() ? p.string() : canon.string();
        if (seen.insert(key).second) {
            libs.push_back(p);
        }
    };

    for (const auto &root : roots) {
        add_lib(root);
        fs::path vdf = root / "steamapps/libraryfolders.vdf";
        std::ifstream ifs(vdf);
        if (!ifs.is_open()) continue;
        std::string line;
        while (std::getline(ifs, line)) {
            std::string k, v;
            if (parse_vdf_kv_line(line, k, v) && k == "path" && !v.empty()) {
                add_lib(fs::path(v));
            }
        }
    }
    return libs;
}

struct ProtonRuntime {
    fs::path steam_root;
    fs::path proton;
    fs::path runtime_entry;
    std::string name;
};

inline std::string vdf_field(const fs::path &file, const std::string &field) {
    std::ifstream input(file);
    for (std::string line; std::getline(input, line);) {
        std::string key, value;
        if (parse_vdf_kv_line(line, key, value) && key == field) return value;
    }
    return {};
}

inline std::string vdf_path_value(const fs::path &file, const std::vector<std::string> &suffix) {
    std::ifstream input(file);
    std::vector<std::string> path;
    std::string key;
    for (char ch; input.get(ch);) {
        if (ch == '/' && input.peek() == '/') {
            std::string comment;
            std::getline(input, comment);
        } else if (ch == '{') {
            path.push_back(std::exchange(key, {}));
        } else if (ch == '}') {
            if (!path.empty()) path.pop_back();
            key.clear();
        } else if (ch == '"') {
            std::string token;
            while (input.get(ch) && ch != '"') {
                if (ch == '\\' && !input.get(ch)) break;
                token += ch;
            }
            if (key.empty()) key = token;
            else {
                if (!suffix.empty() && key == suffix.back() && path.size() + 1 >= suffix.size() &&
                    std::equal(suffix.begin(), suffix.end() - 1,
                               path.end() - static_cast<ptrdiff_t>(suffix.size() - 1))) return token;
                key.clear();
            }
        }
    }
    return {};
}

inline std::string default_proton_name(const fs::path &root) {
    return vdf_path_value(root / "config/config.vdf", {"CompatToolMapping", "0", "name"});
}

// Resolve existing Steam-managed binaries, including libraries on other disks.
inline std::optional<ProtonRuntime> find_proton_runtime(const std::string &home) {
    const auto roots = discover_steam_roots(home);
    const auto libraries = discover_library_folders(roots);
    for (const auto &root : roots) {
        std::vector<fs::path> candidates;
        const std::string preferred = default_proton_name(root);
        std::error_code ec;
        fs::path custom = root / "compatibilitytools.d";
        for (fs::directory_iterator it(custom, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            if (preferred.empty()) continue;
            const std::string install = vdf_path_value(it->path() / "compatibilitytool.vdf",
                {"compat_tools", preferred, "install_path"});
            if (!install.empty()) candidates.push_back(it->path() / install);
            else if (it->path().filename() == preferred) candidates.push_back(it->path());
        }
        for (const auto &library : libraries) {
            fs::path common = library / "steamapps/common";
            ec.clear();
            for (fs::directory_iterator it(common, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                const std::string name = it->path().filename().string();
                if (name.rfind("Proton", 0) != 0) continue;
                const std::string version = name.rfind("Proton ", 0) == 0 ? name.substr(7, name.find('.', 7) - 7) : "";
                if (((preferred == "proton_experimental" || preferred == "proton-experimental") && name == "Proton - Experimental") ||
                    (!version.empty() && preferred == "proton_" + version))
                    candidates.insert(candidates.begin(), it->path());
                else candidates.push_back(it->path());
            }
        }
        for (const auto &candidate : candidates) {
            if (access((candidate / "proton").c_str(), X_OK) != 0) continue;
            const std::string dependency = vdf_field(candidate / "toolmanifest.vdf", "require_tool_appid");
            if (dependency.empty() || dependency.find_first_not_of("0123456789") != std::string::npos) continue;
            for (const auto &library : libraries) {
                const std::string directory = vdf_field(library / "steamapps" / ("appmanifest_" + dependency + ".acf"), "installdir");
                if (directory.empty()) continue;
                fs::path relative(directory);
                if (relative.is_absolute() || relative.has_parent_path()) continue;
                fs::path entry = library / "steamapps/common" / relative / "_v2-entry-point";
                if (access(entry.c_str(), X_OK) == 0)
                    return ProtonRuntime{root, candidate / "proton", entry, candidate.filename().string()};
            }
        }
    }
    return std::nullopt;
}

} // namespace spinel::steam
