#include "default_apps.hpp"
#include <gio/gdesktopappinfo.h>
#include <algorithm>
#include <set>
#include <string_view>

namespace spinel::defaults {
const std::vector<Type> &types() {
    static const std::vector<Type> entries = {
        {"browser", "默认浏览器", "网页与文件夹", {"x-scheme-handler/https", "x-scheme-handler/http"}},
        {"folder", "文件夹", "网页与文件夹", {"inode/directory"}},
        {"mail", "邮件链接", "网页与文件夹", {"x-scheme-handler/mailto"}},
        {"text", "纯文本", "文档", {"text/plain"}},
        {"markdown", "Markdown", "文档", {"text/markdown"}},
        {"html", "HTML 文件", "文档", {"text/html"}},
        {"pdf", "PDF 文档", "文档", {"application/pdf"}},
        {"jpeg", "JPEG 图片", "图片", {"image/jpeg"}},
        {"png", "PNG 图片", "图片", {"image/png"}},
        {"webp", "WebP 图片", "图片", {"image/webp"}},
        {"svg", "SVG 图片", "图片", {"image/svg+xml"}},
        {"mp3", "MP3 音乐", "影音与压缩包", {"audio/mpeg"}},
        {"mp4", "MP4 视频", "影音与压缩包", {"video/mp4"}},
        {"mkv", "MKV 视频", "影音与压缩包", {"video/x-matroska"}},
        {"zip", "ZIP 压缩包", "影音与压缩包", {"application/zip"}}
    };
    return entries;
}
namespace {
GAppInfo *resolve(const std::string &mime) {
    constexpr std::string_view prefix = "x-scheme-handler/";
    if (mime.starts_with(prefix)) return g_app_info_get_default_for_uri_scheme(mime.c_str() + prefix.size());
    return g_app_info_get_default_for_type(mime.c_str(), false);
}
bool desktop_id_valid(const std::string &id) {
    return id.size() > 8 && id.size() <= 512 && id.ends_with(".desktop") &&
        std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127 || c == '/' || c == '\\'; });
}
}
State query(const Type &type) {
    State state{type, {}, {}, {}, false};
    std::set<std::string> seen;
    auto add = [&](GAppInfo *app, bool current) {
        const char *id = app ? g_app_info_get_id(app) : nullptr;
        if (!id || (!current && !g_app_info_should_show(app))) return;
        if (type.id == "browser" && !g_app_info_supports_uris(app)) return;
        if (seen.insert(id).second) state.apps.push_back({id, g_app_info_get_display_name(app)});
    };
    bool first = true;
    for (const auto &mime : type.mime_types) {
        g_autoptr(GAppInfo) app = resolve(mime);
        const std::string id = app && g_app_info_get_id(app) ? g_app_info_get_id(app) : "";
        if (first) { state.current_id = id; state.current_name = app ? g_app_info_get_display_name(app) : ""; first = false; }
        else if (id != state.current_id) state.mixed = true;
        add(app, true);
        GList *apps = g_app_info_get_all_for_type(mime.c_str());
        for (auto *at = apps; at; at = at->next) add(G_APP_INFO(at->data), false);
        g_list_free_full(apps, g_object_unref);
    }
    std::sort(state.apps.begin(), state.apps.end(), [](const App &a, const App &b) {
        return g_utf8_collate(a.name.c_str(), b.name.c_str()) < 0;
    });
    return state;
}
bool set(const std::string &type_id, const std::string &desktop_id, std::string &error) {
    error.clear();
    const auto &entries = types();
    auto at = std::find_if(entries.begin(), entries.end(), [&](const Type &type) { return type.id == type_id; });
    if (at == entries.end() || !desktop_id_valid(desktop_id)) { error = "无效的应用或文件类型。"; return false; }
    const auto state = query(*at);
    if (std::none_of(state.apps.begin(), state.apps.end(), [&](const App &app) { return app.id == desktop_id; })) {
        error = "应用已卸载，或没有声明支持这种类型。请刷新后重新选择。"; return false;
    }
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new(desktop_id.c_str());
    if (!app) { error = "找不到所选应用，请刷新后重试。"; return false; }
    for (const auto &mime : at->mime_types) {
        g_autoptr(GError) failure = nullptr;
        if (!g_app_info_set_as_default_for_type(G_APP_INFO(app), mime.c_str(), &failure)) {
            error = failure ? failure->message : "无法保存默认应用。"; return false;
        }
    }
    // Report the effective result, including higher-priority desktop overrides.
    // GIO writes the standard user mimeapps.list; never edit other desktop files.
    const auto effective = query(*at);
    if (effective.mixed || effective.current_id != desktop_id) {
        error = "所选关联未能生效，当前仍由其他桌面配置决定。"; return false;
    }
    return true;
}
GAppInfo *browser() {
    auto *app = g_app_info_get_default_for_uri_scheme("https");
    return app ? app : g_app_info_get_default_for_uri_scheme("http");
}
bool launch_browser(GAppLaunchContext *context, GError **error) {
    g_autoptr(GAppInfo) app = browser();
    if (!app) { g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "没有可用的默认浏览器，请在默认应用中选择或先安装浏览器。"); return false; }
    return g_app_info_launch(app, nullptr, context, error);
}
bool launch_uri(const std::string &uri, GAppLaunchContext *context, GError **error) {
    if (uri.find('\0') != std::string::npos) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "无效的链接。"); return false;
    }
    if (!g_uri_is_valid(uri.c_str(), G_URI_FLAGS_NONE, error)) return false;
    return g_app_info_launch_default_for_uri(uri.c_str(), context, error);
}
}
