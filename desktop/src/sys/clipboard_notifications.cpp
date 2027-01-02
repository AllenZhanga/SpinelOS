#include "system_control.hpp"
#include "sys_internal.hpp"
#include "common.hpp"
#include "native_shell.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <gio/gio.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxClipboardItems = 40;
constexpr size_t kMaxClipboardBytes = 65536;
constexpr size_t kMaxClipboardImageBytes = 12 * 1024 * 1024;

std::string clip_history_path() {
    return (fs::path(spinel_state_dir()) / "clipboard_history.tsv").string();
}

std::string clip_images_dir() {
    return (fs::path(spinel_state_dir()) / "clip_images").string();
}

uint64_t fnv1a_64(const void *data, size_t len) {
    const auto *p = static_cast<const unsigned char *>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hex64(uint64_t v) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<size_t>(i)] = kHex[v & 0xFu];
        v >>= 4;
    }
    return out;
}

std::string make_clip_id(const std::string &kind, const std::string &key, long long ts) {
    uint64_t h = fnv1a_64(key.data(), key.size()) ^ static_cast<uint64_t>(ts);
    return (kind == "image" ? "img_" : "txt_") + hex64(h).substr(0, 12);
}

std::string format_clip_bytes(size_t bytes) {
    std::ostringstream oss;
    if (bytes >= 1024 * 1024) {
        oss.setf(std::ios::fixed);
        oss.precision(1);
        oss << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MB";
    } else if (bytes >= 1024) {
        oss << ((bytes + 512) / 1024) << " KB";
    } else {
        oss << bytes << " B";
    }
    return oss.str();
}

std::string escape_clip_field(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out;
}

std::string unescape_clip_field(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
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

void sort_and_trim_clip_items(std::vector<ClipboardItem> &items) {
    std::stable_sort(items.begin(), items.end(), [](const ClipboardItem &a, const ClipboardItem &b) {
        if (a.pinned != b.pinned) return a.pinned > b.pinned;
        return a.ts > b.ts;
    });
    std::vector<ClipboardItem> kept;
    kept.reserve(items.size());
    size_t unpinned_count = 0;
    for (auto &it : items) {
        if (it.pinned) {
            kept.push_back(std::move(it));
        } else if (kept.size() < kMaxClipboardItems && unpinned_count < kMaxClipboardItems) {
            kept.push_back(std::move(it));
            ++unpinned_count;
        } else if (it.kind == "image" && !it.image_path.empty()) {
            std::error_code ec;
            fs::remove(it.image_path, ec);
        }
    }
    items = std::move(kept);
}

std::vector<ClipboardItem> read_clip_items_unlocked() {
    std::vector<ClipboardItem> items;
    std::ifstream ifs(clip_history_path());
    if (!ifs.is_open()) return items;
    std::string line;
    while (std::getline(ifs, line) && items.size() < kMaxClipboardItems * 2) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        if (line.rfind("v2\t", 0) == 0) {
            // Format: v2 \t id \t kind \t pinned \t ts \t image_path \t text
            std::vector<std::string> cols;
            size_t start = 0;
            while (cols.size() < 6) {
                auto tab = line.find('\t', start);
                if (tab == std::string::npos) break;
                cols.push_back(line.substr(start, tab - start));
                start = tab + 1;
            }
            cols.push_back(line.substr(start));
            if (cols.size() == 7) {
                ClipboardItem it;
                it.id = unescape_clip_field(cols[1]);
                it.kind = (cols[2] == "image") ? "image" : "text";
                it.pinned = (cols[3] == "1");
                it.ts = std::strtoll(cols[4].c_str(), nullptr, 10);
                it.image_path = unescape_clip_field(cols[5]);
                it.text = unescape_clip_field(cols[6]);
                if (it.kind == "image") {
                    std::error_code ec;
                    if (it.image_path.empty() || !fs::is_regular_file(it.image_path, ec)) continue;
                } else if (it.text.empty()) {
                    continue;
                }
                if (it.id.empty()) it.id = make_clip_id(it.kind, it.kind == "image" ? it.image_path : it.text, it.ts);
                items.push_back(std::move(it));
            }
            continue;
        }

        // Legacy v1 format: ts \t text
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        long long ts = std::strtoll(line.substr(0, tab).c_str(), nullptr, 10);
        std::string txt = unescape_clip_field(line.substr(tab + 1));
        if (!txt.empty()) {
            ClipboardItem it;
            it.text = std::move(txt);
            it.ts = ts;
            it.kind = "text";
            it.id = make_clip_id("text", it.text, ts);
            items.push_back(std::move(it));
        }
    }
    sort_and_trim_clip_items(items);
    return items;
}

void write_clip_items_unlocked(const std::vector<ClipboardItem> &items) {
    std::ostringstream oss;
    for (const auto &it : items) {
        oss << "v2\t"
            << escape_clip_field(it.id) << "\t"
            << (it.kind == "image" ? "image" : "text") << "\t"
            << (it.pinned ? "1" : "0") << "\t"
            << it.ts << "\t"
            << escape_clip_field(it.image_path) << "\t"
            << escape_clip_field(it.text) << "\n";
    }
    write_private_text_file(clip_history_path(), oss.str());
}

void push_clip_item_locked(const std::string &text) {
    if (text.empty() || text.size() > kMaxClipboardBytes) return;
    if (is_sensitive_clipboard_text(text)) return;
    bool has_non_ws = false;
    for (unsigned char c : text) {
        if (!std::isspace(c)) { has_non_ws = true; break; }
    }
    if (!has_non_ws) return;

    std::string lock_path = (fs::path(spinel_state_dir()) / "clipboard.lock").string();
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) ::flock(lfd, LOCK_EX);

    std::vector<ClipboardItem> items = read_clip_items_unlocked();
    long long now_ts = static_cast<long long>(std::time(nullptr));
    bool was_pinned = false;
    std::string prev_id;
    items.erase(std::remove_if(items.begin(), items.end(), [&](const ClipboardItem &it) {
        if (it.kind == "text" && it.text == text) {
            was_pinned = was_pinned || it.pinned;
            if (prev_id.empty()) prev_id = it.id;
            return true;
        }
        return false;
    }), items.end());

    ClipboardItem next;
    next.id = prev_id.empty() ? make_clip_id("text", text, now_ts) : prev_id;
    next.kind = "text";
    next.text = text;
    next.ts = now_ts;
    next.pinned = was_pinned;
    items.insert(items.begin(), std::move(next));
    sort_and_trim_clip_items(items);
    write_clip_items_unlocked(items);

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
}

void push_clip_image_locked(const std::string &png_bytes) {
    static constexpr unsigned char kPngSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (png_bytes.size() < 24 || png_bytes.size() > kMaxClipboardImageBytes) return;
    if (std::memcmp(png_bytes.data(), kPngSig, 8) != 0) return;

    // Read PNG IHDR width/height (big-endian uint32 at offsets 16 and 20)
    auto read_be32 = [&](size_t off) -> uint32_t {
        const auto *b = reinterpret_cast<const unsigned char *>(png_bytes.data() + off);
        return (static_cast<uint32_t>(b[0]) << 24) | (static_cast<uint32_t>(b[1]) << 16) |
               (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
    };
    uint32_t img_w = read_be32(16);
    uint32_t img_h = read_be32(20);
    if (img_w == 0 || img_h == 0 || img_w > 16384 || img_h > 16384) return;

    std::string hash = hex64(fnv1a_64(png_bytes.data(), png_bytes.size()));
    std::error_code ec;
    fs::path img_dir(clip_images_dir());
    fs::create_directories(img_dir, ec);
    ::chmod(img_dir.c_str(), 0700);
    fs::path img_path = img_dir / ("clip_" + hash + ".png");

    if (!fs::is_regular_file(img_path, ec)) {
        int fd = ::open(img_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return;
        size_t off = 0;
        bool ok = true;
        while (off < png_bytes.size()) {
            ssize_t w = ::write(fd, png_bytes.data() + off, png_bytes.size() - off);
            if (w <= 0) { ok = false; break; }
            off += static_cast<size_t>(w);
        }
        ::close(fd);
        if (!ok) {
            fs::remove(img_path, ec);
            return;
        }
    }

    std::string summary = "图片 " + std::to_string(img_w) + "×" + std::to_string(img_h) +
                          " · " + format_clip_bytes(png_bytes.size());

    std::string lock_path = (fs::path(spinel_state_dir()) / "clipboard.lock").string();
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) ::flock(lfd, LOCK_EX);

    std::vector<ClipboardItem> items = read_clip_items_unlocked();
    long long now_ts = static_cast<long long>(std::time(nullptr));
    bool was_pinned = false;
    std::string prev_id;
    items.erase(std::remove_if(items.begin(), items.end(), [&](const ClipboardItem &it) {
        if (it.kind == "image" && it.image_path == img_path.string()) {
            was_pinned = was_pinned || it.pinned;
            if (prev_id.empty()) prev_id = it.id;
            return true;
        }
        return false;
    }), items.end());

    ClipboardItem next;
    next.id = prev_id.empty() ? ("img_" + hash.substr(0, 12)) : prev_id;
    next.kind = "image";
    next.text = summary;
    next.image_path = img_path.string();
    next.ts = now_ts;
    next.pinned = was_pinned;
    items.insert(items.begin(), std::move(next));
    sort_and_trim_clip_items(items);
    write_clip_items_unlocked(items);

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
}

pid_t g_clip_watcher_pid = -1;
pid_t g_clip_img_watcher_pid = -1;

}  // namespace

/* ==================== Notifications, DND & OOBE ==================== */

void sync_notification_theme(bool is_light) {
    fs::path mako_cfg = fs::path(home_dir()) / ".config/mako/config";
    std::ostringstream oss;
    oss << "# SpinelOS Wayland Notification Daemon (mako)\n"
        << "font=Noto Sans CJK SC 11\n"
        << "border-radius=12\n"
        << "border-size=1\n"
        << "padding=12,14\n"
        << "margin=12,12,38,12\n"
        << "width=340\n"
        << "default-timeout=5000\n"
        << "layer=overlay\n"
        << "anchor=top-right\n";
    if (is_light) {
        oss << "background-color=#fffffff0\n"
            << "text-color=#0f172a\n"
            << "border-color=#0f172a24\n"
            << "progress-color=over #0284c733\n";
    } else {
        oss << "background-color=#111827f0\n"
            << "text-color=#f8fafc\n"
            << "border-color=#ffffff2e\n"
            << "progress-color=over #38bdf833\n";
    }
    oss << "\n[mode=do-not-disturb]\n"
        << "invisible=1\n";
    if (write_text_file(mako_cfg.string(), oss.str()) && has_executable("makoctl")) {
        const char *isolated = std::getenv("SPINEL_TEST_ISOLATED");
        if (!isolated || *isolated != '1') {
            spawn_argv_detached({"makoctl", "reload"});
        }
    }
}

bool get_dnd_enabled() {
    std::string val = trim_copy(read_first_line(
        (fs::path(home_dir()) / ".config/spinelos/dnd.conf").string(), "false"
    ));
    return val == "true" || val == "1";
}

void toggle_dnd_mode(AppState *state) {
    bool next = !get_dnd_enabled();
    fs::path p = fs::path(home_dir()) / ".config/spinelos/dnd.conf";
    write_text_file(p.string(), next ? "true\n" : "false\n");
    if (has_executable("makoctl")) {
        spawn_argv_detached({"makoctl", "mode", next ? "-a" : "-r", "do-not-disturb"});
    }
    append_app_log(std::string("[Notify] 勿扰模式已") + (next ? "开启" : "关闭"));
    native_shell_sync_perf(state);
}

std::vector<NotificationHistoryItem> fetch_notification_history() {
    std::vector<NotificationHistoryItem> items;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return items;

    auto collect_from = [&](const char *method) {
        GVariant *outer = g_dbus_connection_call_sync(
            bus, "org.freedesktop.Notifications", "/fr/emersion/Mako", "fr.emersion.Mako",
            method, nullptr, G_VARIANT_TYPE("(aa{sv})"),
            G_DBUS_CALL_FLAGS_NO_AUTO_START, 250, nullptr, nullptr);
        if (!outer) {
            outer = g_dbus_connection_call_sync(
                bus, "fr.emersion.Mako", "/fr/emersion/Mako", "fr.emersion.Mako",
                method, nullptr, G_VARIANT_TYPE("(aa{sv})"),
                G_DBUS_CALL_FLAGS_NO_AUTO_START, 250, nullptr, nullptr);
        }
        if (!outer) return;
        GVariant *arr = g_variant_get_child_value(outer, 0);
        gsize n = g_variant_n_children(arr);
        for (gsize i = 0; i < n && items.size() < 20; ++i) {
            GVariant *dict = g_variant_get_child_value(arr, i);
            auto get_str = [&](const char *k) -> std::string {
                GVariant *v = g_variant_lookup_value(dict, k, G_VARIANT_TYPE_STRING);
                if (!v) return "";
                const char *s = g_variant_get_string(v, nullptr);
                std::string out = s ? s : "";
                g_variant_unref(v);
                return out;
            };
            NotificationHistoryItem it;
            if (GVariant *vid = g_variant_lookup_value(dict, "id", nullptr)) {
                if (g_variant_is_of_type(vid, G_VARIANT_TYPE_UINT32)) it.id = g_variant_get_uint32(vid);
                else if (g_variant_is_of_type(vid, G_VARIANT_TYPE_INT32)) it.id = static_cast<uint32_t>(std::max(0, g_variant_get_int32(vid)));
                g_variant_unref(vid);
            }
            it.app_name = get_str("app-name");
            it.summary = get_str("summary");
            it.body = get_str("body");
            if (!it.summary.empty() || !it.body.empty()) {
                bool dup = false;
                for (const auto &ex : items) {
                    if (ex.id != 0 && ex.id == it.id) { dup = true; break; }
                }
                if (!dup) items.push_back(std::move(it));
            }
            g_variant_unref(dict);
        }
        g_variant_unref(arr);
        g_variant_unref(outer);
    };

    collect_from("ListNotifications");
    collect_from("ListHistory");
    g_object_unref(bus);
    return items;
}

void dismiss_all_notifications() {
    if (has_executable("makoctl")) {
        std::string out;
        int rc = 1;
        if (run_argv_capture({"makoctl", "dismiss", "-a"}, out, rc) && rc == 0) {
            return;
        }
    }
    if (GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr)) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&b, "{sv}", "all", g_variant_new_boolean(TRUE));
        GVariant *args = g_variant_new("(@a{sv})", g_variant_builder_end(&b));
        GVariant *res = g_dbus_connection_call_sync(
            bus, "org.freedesktop.Notifications", "/fr/emersion/Mako", "fr.emersion.Mako",
            "DismissNotifications", args, nullptr,
            G_DBUS_CALL_FLAGS_NO_AUTO_START, 250, nullptr, nullptr);
        if (res) g_variant_unref(res);
        g_object_unref(bus);
    }
}

bool is_welcome_completed() {
    std::error_code ec;
    return fs::exists(fs::path(home_dir()) / ".config/spinelos/welcome_done", ec);
}

void mark_welcome_completed() {
    fs::path p = fs::path(home_dir()) / ".config/spinelos/welcome_done";
    write_text_file(p.string(), "completed=1\n");
    append_app_log("[OOBE] 首次开机引导已完成");
}

void push_welcome_status(AppState *state) {
    if (!state || !state->welcome_view) return;
    TelemetrySnapshot tel = collect_telemetry();
    ProxyConfig p = load_proxy_config();
    bool steam_installed = has_executable("steam");
    bool completed = is_welcome_completed();
    std::ostringstream js;
    js << "window.__spinelWelcomeStatus && window.__spinelWelcomeStatus({"
       << "\"steam_installed\":" << (steam_installed ? "true" : "false") << ","
       << "\"proxy_enabled\":" << (p.enabled ? "true" : "false") << ","
       << "\"completed\":" << (completed ? "true" : "false") << ","
       << "\"is_live\":" << (tel.is_live ? "true" : "false") << ","
       << "\"gpu\":\"" << json_escape(tel.gpu) << "\","
       << "\"net\":\"" << json_escape(tel.net) << "\""
       << "});";
    eval_js(state->welcome_view, js.str());
}

/* ==================== Clipboard History & Watcher ==================== */

bool is_sensitive_clipboard_text(const std::string &text) {
    std::string t = trim_copy(text);
    if (t.empty()) return false;
    if (t.find("-----BEGIN ") != std::string::npos && t.find("PRIVATE KEY-----") != std::string::npos) {
        return true;
    }
    static constexpr const char *kSecretPrefixes[] = {
        "sk-", "ghp_", "gho_", "ghu_", "ghs_", "github_pat_", "AKIA", "xoxb-", "xoxp-", "Bearer "
    };
    for (const char *pfx : kSecretPrefixes) {
        if (t.rfind(pfx, 0) == 0 && t.size() >= 18 && t.find('\n') == std::string::npos) {
            return true;
        }
    }
    return false;
}

int run_clipboard_hook_from_stdin() {
    std::string buf;
    std::array<char, 4096> chunk{};
    ssize_t n = 0;
    while ((n = ::read(STDIN_FILENO, chunk.data(), chunk.size())) > 0) {
        if (buf.size() + static_cast<size_t>(n) > kMaxClipboardBytes) {
            return 0;  // Skip huge clipboard blobs
        }
        buf.append(chunk.data(), static_cast<size_t>(n));
    }
    push_clip_item_locked(buf);
    return 0;
}

int run_clipboard_image_hook_from_stdin() {
    std::string buf;
    std::array<char, 16384> chunk{};
    ssize_t n = 0;
    while ((n = ::read(STDIN_FILENO, chunk.data(), chunk.size())) > 0) {
        if (buf.size() + static_cast<size_t>(n) > kMaxClipboardImageBytes) {
            return 0;
        }
        buf.append(chunk.data(), static_cast<size_t>(n));
    }
    push_clip_image_locked(buf);
    return 0;
}

std::vector<ClipboardItem> load_clipboard_history() {
    std::string lock_path = (fs::path(spinel_state_dir()) / "clipboard.lock").string();
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) ::flock(lfd, LOCK_SH);
    auto items = read_clip_items_unlocked();
    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
    return items;
}

void clear_clipboard_history(bool keep_pinned) {
    std::string lock_path = (fs::path(spinel_state_dir()) / "clipboard.lock").string();
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) ::flock(lfd, LOCK_EX);
    std::error_code ec;
    auto items = read_clip_items_unlocked();
    if (keep_pinned) {
        std::vector<ClipboardItem> pinned;
        for (auto &it : items) {
            if (it.pinned) {
                pinned.push_back(std::move(it));
            } else if (it.kind == "image" && !it.image_path.empty()) {
                fs::remove(it.image_path, ec);
            }
        }
        if (pinned.empty()) fs::remove(clip_history_path(), ec);
        else write_clip_items_unlocked(pinned);
    } else {
        for (const auto &it : items) {
            if (it.kind == "image" && !it.image_path.empty()) fs::remove(it.image_path, ec);
        }
        fs::remove(clip_history_path(), ec);
    }
    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
}

bool toggle_pin_clipboard_item(const std::string &id) {
    if (id.empty()) return false;
    std::string lock_path = (fs::path(spinel_state_dir()) / "clipboard.lock").string();
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) ::flock(lfd, LOCK_EX);
    auto items = read_clip_items_unlocked();
    bool found = false;
    for (auto &it : items) {
        if (it.id == id) {
            it.pinned = !it.pinned;
            found = true;
            break;
        }
    }
    if (found) {
        sort_and_trim_clip_items(items);
        write_clip_items_unlocked(items);
    }
    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
    return found;
}

bool delete_clipboard_item(const std::string &id) {
    if (id.empty()) return false;
    std::string lock_path = (fs::path(spinel_state_dir()) / "clipboard.lock").string();
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) ::flock(lfd, LOCK_EX);
    auto items = read_clip_items_unlocked();
    bool found = false;
    std::error_code ec;
    items.erase(std::remove_if(items.begin(), items.end(), [&](const ClipboardItem &it) {
        if (it.id == id) {
            found = true;
            if (it.kind == "image" && !it.image_path.empty()) fs::remove(it.image_path, ec);
            return true;
        }
        return false;
    }), items.end());
    if (found) write_clip_items_unlocked(items);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
    return found;
}

bool copy_image_file_to_clipboard(const std::string &image_path) {
    std::error_code ec;
    if (image_path.empty() || !fs::is_regular_file(image_path, ec)) return false;
    if (!has_executable("wl-copy")) return false;
    int fd = ::open(image_path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    pid_t pid = ::fork();
    if (pid == 0) {
        pid_t grand = ::fork();
        if (grand != 0) _exit(0);
        ::setsid();
        ::dup2(fd, STDIN_FILENO);
        if (fd > 2) ::close(fd);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::execlp("wl-copy", "wl-copy", "--type", "image/png", nullptr);
        _exit(127);
    }
    ::close(fd);
    if (pid > 0) {
        ::waitpid(pid, nullptr, 0);
        return true;
    }
    return false;
}

bool copy_clipboard_item_by_id(const std::string &id) {
    auto items = load_clipboard_history();
    for (const auto &it : items) {
        if (it.id == id) {
            if (it.kind == "image") return copy_image_file_to_clipboard(it.image_path);
            copy_text_to_clipboard(it.text);
            return true;
        }
    }
    return false;
}

void copy_text_to_clipboard(const std::string &text) {
    if (text.empty()) return;
    push_clip_item_locked(text);
    if (!has_executable("wl-copy")) return;

    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) return;

    pid_t pid = ::fork();
    if (pid == 0) {
        pid_t grand = ::fork();
        if (grand != 0) _exit(0);
        ::setsid();
        ::dup2(pipefd[0], STDIN_FILENO);
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::execlp("wl-copy", "wl-copy", nullptr);
        _exit(127);
    }
    ::close(pipefd[0]);
    if (pid > 0) {
        size_t off = 0;
        while (off < text.size()) {
            ssize_t w = ::write(pipefd[1], text.data() + off, text.size() - off);
            if (w <= 0) break;
            off += static_cast<size_t>(w);
        }
        ::close(pipefd[1]);
        ::waitpid(pid, nullptr, 0);
    } else {
        ::close(pipefd[1]);
    }
}

void start_clipboard_watcher() {
    if (!has_executable("wl-paste")) return;
    std::array<char, 512> self_buf{};
    ssize_t slen = ::readlink("/proc/self/exe", self_buf.data(), self_buf.size() - 1);
    std::string self_exe = (slen > 0) ? std::string(self_buf.data(), static_cast<size_t>(slen))
                                      : "/usr/local/bin/spinel-shell";

    if (g_clip_watcher_pid <= 0) {
        pid_t pid = ::fork();
        if (pid == 0) {
            ::prctl(PR_SET_PDEATHSIG, SIGTERM);
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > 2) ::close(devnull);
            }
            ::execlp("wl-paste", "wl-paste", "--no-newline", "--type", "text", "--watch",
                     self_exe.c_str(), "--clip-hook", nullptr);
            _exit(127);
        }
        if (pid > 0) g_clip_watcher_pid = pid;
    }

    if (g_clip_img_watcher_pid <= 0) {
        pid_t pid = ::fork();
        if (pid == 0) {
            ::prctl(PR_SET_PDEATHSIG, SIGTERM);
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > 2) ::close(devnull);
            }
            ::execlp("wl-paste", "wl-paste", "--type", "image/png", "--watch",
                     self_exe.c_str(), "--clip-hook-image", nullptr);
            _exit(127);
        }
        if (pid > 0) g_clip_img_watcher_pid = pid;
    }
}

void stop_clipboard_watcher() {
    if (g_clip_watcher_pid > 0) {
        ::kill(g_clip_watcher_pid, SIGTERM);
        ::waitpid(g_clip_watcher_pid, nullptr, 0);
        g_clip_watcher_pid = -1;
    }
    if (g_clip_img_watcher_pid > 0) {
        ::kill(g_clip_img_watcher_pid, SIGTERM);
        ::waitpid(g_clip_img_watcher_pid, nullptr, 0);
        g_clip_img_watcher_pid = -1;
    }
}
