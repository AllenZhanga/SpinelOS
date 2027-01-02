#include "files_appimage.hpp"
#include "common.hpp"
#include "files_ops.hpp"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace spinel::files {
namespace {

std::string strip_appimage_suffix(std::string stem) {
    // Strip trailing .AppImage (case-insensitive)
    std::string low = to_lower_copy(stem);
    const std::string ext = ".appimage";
    if (low.size() > ext.size() && low.compare(low.size() - ext.size(), ext.size(), ext) == 0) {
        stem.resize(stem.size() - ext.size());
    }

    // Strip common architecture/version tokens from the end (e.g. "-x86_64", "-1.2.3", "_amd64")
    auto strip_token = [](std::string &s) -> bool {
        auto sep = s.find_last_of("-_");
        if (sep == std::string::npos || sep == 0) return false;
        std::string tail = to_lower_copy(s.substr(sep + 1));
        if (tail == "x86_64" || tail == "x86" || tail == "amd64" || tail == "arm64" ||
            tail == "aarch64" || tail == "linux" || tail == "glibc" || tail == "musl") {
            s.resize(sep);
            return true;
        }
        // Version token: starts with digit or 'v'+digit, contains only digits/dots/letters
        if ((!tail.empty() && std::isdigit(static_cast<unsigned char>(tail[0]))) ||
            (tail.size() > 1 && tail[0] == 'v' && std::isdigit(static_cast<unsigned char>(tail[1])))) {
            bool all_ver = true;
            for (unsigned char c : tail) {
                if (!(std::isalnum(c) || c == '.' || c == '+')) {
                    all_ver = false;
                    break;
                }
            }
            if (all_ver) {
                s.resize(sep);
                return true;
            }
        }
        return false;
    };

    for (int i = 0; i < 4; ++i) {
        if (!strip_token(stem)) break;
    }
    return trim_copy(stem);
}

std::string sanitize_desktop_line(std::string s) {
    for (char &c : s) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    return trim_copy(s);
}

std::string quote_desktop_exec(const std::string &path_str) {
    std::string out;
    out.reserve(path_str.size() + 4);
    out.push_back('"');
    for (char c : path_str) {
        if (c == '"' || c == '\\' || c == '$' || c == '`') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

struct ExtractedMetadata {
    std::string name;
    std::string categories;
    std::string wm_class;
    fs::path icon_file;
};

ExtractedMetadata extract_appimage_metadata(const fs::path &installed_appimage,
                                            const std::string &id,
                                            const fs::path &icons_dir) {
    ExtractedMetadata meta;
    std::string tmpl = (fs::temp_directory_path() / "spinel-appimage-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *dir_c = mkdtemp(buf.data());
    if (!dir_c) return meta;
    fs::path tmp_dir(dir_c);

    auto cleanup = [&]() {
        std::error_code ec;
        fs::remove_all(tmp_dir, ec);
    };

    // Extract desktop and icon files safely inside the scratch dir using timeout
    auto run_extract = [&](const std::string &pattern) {
        std::vector<std::string> argv;
        if (has_executable("timeout")) {
            argv = {"timeout", "10s", "env", "-C", tmp_dir.string(),
                    "APPIMAGE_EXTRACT_AND_RUN=0",
                    installed_appimage.string(), "--appimage-extract", pattern};
        } else {
            argv = {"env", "-C", tmp_dir.string(),
                    "APPIMAGE_EXTRACT_AND_RUN=0",
                    installed_appimage.string(), "--appimage-extract", pattern};
        }
        std::string out;
        int rc = 1;
        run_argv_capture(argv, out, rc);
    };

    run_extract("*.desktop");
    run_extract(".DirIcon");
    run_extract("*.png");
    run_extract("*.svg");

    fs::path squash = tmp_dir / "squashfs-root";
    std::error_code ec;
    if (!fs::is_directory(squash, ec)) {
        cleanup();
        return meta;
    }

    // 1. Parse first top-level .desktop file
    std::string wanted_icon_name;
    for (const auto &entry : fs::directory_iterator(squash, fs::directory_options::skip_permission_denied, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (to_lower_copy(entry.path().extension().string()) != ".desktop") continue;
        std::ifstream ifs(entry.path());
        std::string line;
        bool in_main = false;
        while (std::getline(ifs, line)) {
            line = trim_copy(line);
            if (line.empty() || line.front() == '#') continue;
            if (line.front() == '[') {
                in_main = (line == "[Desktop Entry]");
                continue;
            }
            if (!in_main) continue;
            if (line.rfind("Name=", 0) == 0 && meta.name.empty()) {
                meta.name = sanitize_desktop_line(line.substr(5));
            } else if (line.rfind("Categories=", 0) == 0 && meta.categories.empty()) {
                meta.categories = sanitize_desktop_line(line.substr(11));
            } else if (line.rfind("StartupWMClass=", 0) == 0 && meta.wm_class.empty()) {
                meta.wm_class = sanitize_desktop_line(line.substr(15));
            } else if (line.rfind("Icon=", 0) == 0 && wanted_icon_name.empty()) {
                wanted_icon_name = sanitize_desktop_line(line.substr(5));
            }
        }
        break;
    }

    // 2. Find best icon candidate (.DirIcon or matching .png/.svg)
    fs::path best_icon;
    std::uintmax_t best_size = 0;

    auto consider_icon = [&](const fs::path &p) {
        std::error_code iec;
        fs::path resolved = fs::canonical(p, iec);
        if (iec || !fs::is_regular_file(resolved, iec)) return;
        std::string rel_check = resolved.string();
        if (rel_check.rfind(squash.string(), 0) != 0) return;  // guard against symlinks escaping squashfs-root
        std::uintmax_t sz = fs::file_size(resolved, iec);
        if (iec || sz == 0 || sz > 8ULL * 1024ULL * 1024ULL) return;
        if (best_icon.empty() || sz > best_size) {
            best_icon = resolved;
            best_size = sz;
        }
    };

    if (fs::exists(squash / ".DirIcon", ec)) {
        consider_icon(squash / ".DirIcon");
    }
    if (best_icon.empty() && !wanted_icon_name.empty()) {
        for (const char *ext : {".png", ".svg"}) {
            fs::path cand = squash / (wanted_icon_name + ext);
            if (fs::exists(cand, ec)) consider_icon(cand);
        }
    }
    if (best_icon.empty()) {
        for (const auto &entry : fs::directory_iterator(squash, fs::directory_options::skip_permission_denied, ec)) {
            std::string ext = to_lower_copy(entry.path().extension().string());
            if (ext == ".png" || ext == ".svg") consider_icon(entry.path());
        }
    }

    if (!best_icon.empty()) {
        std::string ext = to_lower_copy(best_icon.extension().string());
        if (ext != ".svg") ext = ".png";
        fs::create_directories(icons_dir, ec);
        fs::path dest_icon = icons_dir / ("spinel-appimage-" + id + ext);
        fs::copy_file(best_icon, dest_icon, fs::copy_options::overwrite_existing, ec);
        if (!ec) meta.icon_file = dest_icon;
    }

    cleanup();
    return meta;
}

}  // namespace

bool is_appimage_file(const fs::path &path) {
    return to_lower_copy(path.extension().string()) == ".appimage";
}

fs::path managed_appimages_dir() {
    return fs::path(home_dir()) / ".local/opt/spinel-appimages";
}

bool is_in_managed_appimages_dir(const fs::path &path) {
    std::error_code ec;
    fs::path root = fs::weakly_canonical(managed_appimages_dir(), ec);
    fs::path cand = fs::weakly_canonical(path, ec);
    std::string rs = root.string();
    std::string cs = cand.string();
    return !rs.empty() && (cs == rs || cs.rfind(rs + "/", 0) == 0);
}

std::string derive_appimage_id(const fs::path &path) {
    std::string cleaned = strip_appimage_suffix(path.filename().string());
    if (cleaned.empty()) cleaned = path.stem().string();
    std::string slug = sanitize_app_slug(cleaned);
    return slug.empty() ? "appimage" : slug;
}

std::string derive_appimage_display_name(const fs::path &path) {
    std::string cleaned = strip_appimage_suffix(path.filename().string());
    if (cleaned.empty()) cleaned = path.stem().string();
    for (char &c : cleaned) {
        if (c == '_' || c == '-') c = ' ';
    }
    cleaned = trim_copy(cleaned);
    if (!cleaned.empty()) {
        cleaned[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(cleaned[0])));
    }
    return cleaned.empty() ? "AppImage 应用" : cleaned;
}

std::string build_appimage_desktop_entry(const std::string &name,
                                         const fs::path &appimage_path,
                                         const std::string &icon,
                                         const std::string &categories,
                                         const std::string &wm_class) {
    std::string clean_name = sanitize_desktop_line(name);
    if (clean_name.empty()) clean_name = derive_appimage_display_name(appimage_path);
    std::string clean_icon = sanitize_desktop_line(icon);
    if (clean_icon.empty()) clean_icon = "application-x-executable";
    std::string clean_cat = sanitize_desktop_line(categories);
    if (clean_cat.empty()) clean_cat = "Utility;Application;";
    if (clean_cat.back() != ';') clean_cat.push_back(';');
    std::string clean_wm = sanitize_desktop_line(wm_class);

    std::ostringstream oss;
    oss << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Name=" << clean_name << "\n"
        << "Exec=" << quote_desktop_exec(appimage_path.string()) << " %U\n"
        << "Icon=" << clean_icon << "\n"
        << "Terminal=false\n"
        << "Categories=" << clean_cat << "\n";
    if (!clean_wm.empty()) {
        oss << "StartupWMClass=" << clean_wm << "\n";
    }
    oss << "X-Spinel-AppImage=true\n"
        << "X-Spinel-AppImage-Path=" << sanitize_desktop_line(appimage_path.string()) << "\n";
    return oss.str();
}

std::optional<ManagedAppImage> parse_appimage_desktop_file(const fs::path &desktop_path) {
    std::ifstream ifs(desktop_path);
    if (!ifs.is_open()) return std::nullopt;

    bool is_managed = false;
    ManagedAppImage app;
    app.desktop_path = desktop_path;

    std::string stem = desktop_path.stem().string();
    const std::string prefix = "spinel-appimage-";
    if (stem.rfind(prefix, 0) == 0) {
        app.id = stem.substr(prefix.size());
    } else {
        app.id = stem;
    }

    std::string line;
    bool in_main = false;
    while (std::getline(ifs, line)) {
        line = trim_copy(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.front() == '[') {
            in_main = (line == "[Desktop Entry]");
            continue;
        }
        if (!in_main) continue;
        if (line == "X-Spinel-AppImage=true") {
            is_managed = true;
        } else if (line.rfind("Name=", 0) == 0 && app.name.empty()) {
            app.name = trim_copy(line.substr(5));
        } else if (line.rfind("X-Spinel-AppImage-Path=", 0) == 0) {
            app.appimage_path = fs::path(trim_copy(line.substr(23)));
        } else if (line.rfind("Icon=", 0) == 0) {
            std::string ico = trim_copy(line.substr(5));
            if (!ico.empty() && ico.front() == '/') app.icon_path = fs::path(ico);
        }
    }

    if (!is_managed || app.appimage_path.empty()) return std::nullopt;
    if (app.name.empty()) app.name = derive_appimage_display_name(app.appimage_path);
    return app;
}

std::vector<ManagedAppImage> list_managed_appimages(const fs::path &apps_dir) {
    std::vector<ManagedAppImage> out;
    fs::path dir = apps_dir.empty() ? (fs::path(home_dir()) / ".local/share/applications") : apps_dir;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;

    for (const auto &entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::string fname = entry.path().filename().string();
        if (fname.rfind("spinel-appimage-", 0) != 0) continue;
        if (to_lower_copy(entry.path().extension().string()) != ".desktop") continue;
        auto parsed = parse_appimage_desktop_file(entry.path());
        if (parsed) out.push_back(std::move(*parsed));
    }
    std::sort(out.begin(), out.end(), [](const ManagedAppImage &a, const ManagedAppImage &b) {
        return to_lower_copy(a.name) < to_lower_copy(b.name);
    });
    return out;
}

std::optional<ManagedAppImage> find_managed_appimage_by_binary(const fs::path &appimage_path,
                                                               const fs::path &apps_dir) {
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(appimage_path, ec);
    for (const auto &app : list_managed_appimages(apps_dir)) {
        fs::path a_canon = fs::weakly_canonical(app.appimage_path, ec);
        if (a_canon == canon || app.appimage_path == appimage_path) return app;
    }
    return std::nullopt;
}

AppImageInstallResult install_appimage_managed(const fs::path &source_path,
                                               const std::string &custom_name,
                                               bool move_source) {
    AppImageInstallResult res;
    std::error_code ec;
    if (!fs::is_regular_file(source_path, ec)) {
        res.error = "找不到源文件: " + source_path.string();
        return res;
    }
    if (!is_appimage_file(source_path)) {
        res.error = "所选文件不是有效的 .AppImage 包。";
        return res;
    }

    std::string id = derive_appimage_id(source_path);
    fs::path opt_dir = managed_appimages_dir();
    fs::path apps_dir = fs::path(home_dir()) / ".local/share/applications";
    fs::path icons_dir = fs::path(home_dir()) / ".local/share/icons/hicolor/256x256/apps";
    fs::create_directories(opt_dir, ec);
    if (ec) {
        res.error = "无法创建托管目录: " + ec.message();
        return res;
    }
    fs::create_directories(apps_dir, ec);
    if (ec) {
        res.error = "无法创建应用菜单目录: " + ec.message();
        return res;
    }

    fs::path dest_bin = opt_dir / (id + ".AppImage");
    fs::path src_canon = fs::weakly_canonical(source_path, ec);
    fs::path dst_canon = fs::weakly_canonical(dest_bin, ec);
    if (src_canon != dst_canon) {
        if (move_source) {
            fs::rename(source_path, dest_bin, ec);
            if (ec) {
                ec.clear();
                fs::copy_file(source_path, dest_bin, fs::copy_options::overwrite_existing, ec);
                if (!ec) {
                    std::error_code rm_ec;
                    fs::remove(source_path, rm_ec);
                }
            }
        } else {
            fs::copy_file(source_path, dest_bin, fs::copy_options::overwrite_existing, ec);
        }
        if (ec) {
            res.error = "复制 AppImage 失败: " + ec.message();
            return res;
        }
    }

    auto st = fs::status(dest_bin, ec);
    if (!ec) {
        fs::permissions(dest_bin,
                        st.permissions() | fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                        ec);
    }

    ExtractedMetadata meta = extract_appimage_metadata(dest_bin, id, icons_dir);
    std::string final_name = trim_copy(custom_name);
    if (final_name.empty()) final_name = !meta.name.empty() ? meta.name : derive_appimage_display_name(source_path);
    std::string icon_ref = !meta.icon_file.empty() ? meta.icon_file.string() : "application-x-executable";

    fs::path desk_path = apps_dir / ("spinel-appimage-" + id + ".desktop");
    std::string desktop_content = build_appimage_desktop_entry(
        final_name, dest_bin, icon_ref, meta.categories, meta.wm_class);

    std::ofstream ofs(desk_path, std::ios::trunc);
    if (!ofs.is_open()) {
        res.error = "无法写入桌面入口: " + desk_path.string();
        return res;
    }
    ofs << desktop_content;
    ofs.close();

    if (has_executable("update-desktop-database")) {
        std::string out;
        int rc = 1;
        run_argv_capture({"update-desktop-database", apps_dir.string()}, out, rc);
    }

    res.ok = true;
    res.app = ManagedAppImage{id, final_name, dest_bin, desk_path, meta.icon_file};
    return res;
}

bool uninstall_managed_appimage(const ManagedAppImage &app, std::string &error_out) {
    std::error_code ec;
    if (!app.desktop_path.empty() && fs::exists(app.desktop_path, ec)) {
        fs::remove(app.desktop_path, ec);
        if (ec) {
            error_out = "无法删除快捷方式: " + ec.message();
            return false;
        }
    }
    if (!app.appimage_path.empty() && is_in_managed_appimages_dir(app.appimage_path)) {
        fs::remove(app.appimage_path, ec);
        if (ec) {
            error_out = "无法删除 AppImage 文件: " + ec.message();
            return false;
        }
    }
    if (!app.icon_path.empty()) {
        fs::path icons_dir = fs::path(home_dir()) / ".local/share/icons/hicolor/256x256/apps";
        std::string icon_s = app.icon_path.string();
        if (icon_s.rfind(icons_dir.string() + "/spinel-appimage-", 0) == 0) {
            fs::remove(app.icon_path, ec);
        }
    }
    fs::path apps_dir = fs::path(home_dir()) / ".local/share/applications";
    if (has_executable("update-desktop-database")) {
        std::string out;
        int rc = 1;
        run_argv_capture({"update-desktop-database", apps_dir.string()}, out, rc);
    }
    return true;
}

}  // namespace spinel::files
