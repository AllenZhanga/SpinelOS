#include "ai/os_atomics.hpp"
#include "app_state.hpp"
#include "common.hpp"
#include "desktop_apps.hpp"
#include "ipc_router.hpp"
#include "native_shell.hpp"
#include "sandbox_manager.hpp"
#include "steam_library.hpp"
#include "spinel_dialog.hpp"
#include "system_control.hpp"
#include "theme_manager.hpp"

#if SPINEL_HAS_WEBKIT
#include "ai/agent_bus.hpp"
#include "ai/agent_perms.hpp"
#include "ai/intent_engine.hpp"
#include "ai/json_util.hpp"
#include "ai/surface_spec.hpp"
#include "ai/task_inbox.hpp"
#include "app_store.hpp"
#include "installer.hpp"
#include "phone_drop.hpp"
#include "sys/ime_dict_manager.hpp"
#include <malloc.h>
#include <thread>
#include <webkit/webkit.h>
#else
#include "relay_client.hpp"
#include "shell/dual_boot.hpp"
#include "window_tracker.hpp"
#endif

#include <gtk/gtk.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace fs = std::filesystem;

namespace {

GtkApplication *g_app = nullptr;
AppState *g_active_app_state = nullptr;

bool is_ai_guide_dismissed() {
    std::error_code ec;
    return fs::exists(fs::path(home_dir()) / ".config/spinelos/ai_guide_dismissed", ec);
}

#if !SPINEL_HAS_WEBKIT
bool has_configured_ai_api_key_fast() {
    if (const char *env_k = std::getenv("DEEPSEEK_API_KEY"); env_k && *env_k && !trim_copy(env_k).empty()) {
        return true;
    }
    std::string secret_path;
    if (const char *ov = std::getenv("SPINEL_AI_SECRET_PATH"); ov && *ov) {
        secret_path = ov;
    } else {
        const char *xdg = std::getenv("XDG_CONFIG_HOME");
        secret_path = ((xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.config")) + "/spinelos/ai_secret.conf";
    }
    std::ifstream sin(secret_path);
    std::string line;
    while (std::getline(sin, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (trim_copy(line.substr(0, eq)) == "api_key" && !trim_copy(line.substr(eq + 1)).empty()) {
            return true;
        }
    }
    return false;
}
#endif

struct SpawnEarlyExitMsg {
    std::string tag;
    int exit_code = 0;
    int term_sig = 0;
    std::string log_tail;
};

std::string format_spawn_tag_label(const std::string &tag) {
    if (tag == "Files") return "文件管理";
    if (tag == "Terminal") return "终端";
    if (tag == "IME-Config") return "输入法配置";
    if (tag.rfind("App:", 0) == 0) return tag.substr(4);
    if (tag.rfind("Store:", 0) == 0) return tag.substr(6);
    if (tag.rfind("SteamGame:", 0) == 0) return "Steam 游戏 (" + tag.substr(10) + ")";
    return tag.empty() ? "应用程序" : tag;
}

void on_spawn_early_exit(const std::string &tag, int exit_code, int term_sig, const std::string &log_tail) {
    auto *msg = new SpawnEarlyExitMsg{tag, exit_code, term_sig, log_tail};
    g_idle_add(+[](gpointer d) -> gboolean {
        std::unique_ptr<SpawnEarlyExitMsg> m(static_cast<SpawnEarlyExitMsg *>(d));
        AppState *st = g_active_app_state;
        if (!st || st->shutting_down.load()) return G_SOURCE_REMOVE;
        native_shell_finish_launching(st, m->tag);

        std::string reason;
        if (m->term_sig > 0) {
            const char *sname = strsignal(m->term_sig);
            reason = "程序异常崩溃退出（信号 " + std::to_string(m->term_sig) +
                     (sname ? std::string(" / ") + sname : "") + "）";
        } else if (m->exit_code == 127) {
            reason = "找不到可执行程序或缺少运行库（退出码 127）";
        } else {
            reason = "程序启动后异常退出（退出码 " + std::to_string(m->exit_code) + "）";
        }
        if (!m->log_tail.empty()) {
            reason += "\n" + m->log_tail;
        }
        reason += "\n详情日志: ~/.local/state/spinelos/apps.log";
        notify_app_launch_failure(format_spawn_tag_label(m->tag), reason);
        return G_SOURCE_REMOVE;
    }, msg);
}

void notify_dbus_action(const char *bus_name,
                        const char *obj_path,
                        const char *action_name,
                        bool sync = false,
                        const char *str_param = nullptr) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return;
    GVariantBuilder params;
    g_variant_builder_init(&params, G_VARIANT_TYPE("av"));
    if (str_param) {
        g_variant_builder_add(&params, "v", g_variant_new_string(str_param));
    }
    GVariantBuilder empty_platform;
    g_variant_builder_init(&empty_platform, G_VARIANT_TYPE("a{sv}"));
    GVariant *args = g_variant_new("(s@av@a{sv})",
                                   action_name,
                                   g_variant_builder_end(&params),
                                   g_variant_builder_end(&empty_platform));
    if (sync) {
        GVariant *res = g_dbus_connection_call_sync(
            bus, bus_name, obj_path, "org.gtk.Actions", "Activate",
            args, nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 600, nullptr, nullptr);
        if (res) g_variant_unref(res);
    } else {
        g_dbus_connection_call(
            bus, bus_name, obj_path, "org.gtk.Actions", "Activate",
            args, nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr, nullptr);
    }
    g_object_unref(bus);
}

#if SPINEL_HAS_WEBKIT

spinel::drop::PhoneDropServer g_phone_drop;
guint g_drop_timer_id = 0;

struct AppWindowSlotCtx {
    AppState *state = nullptr;
    GtkWindow **win_slot = nullptr;
    WebKitWebView **view_slot = nullptr;
};

std::string resolve_ui_uri(const std::string &page_query) {
    std::error_code ec;
    if (const char *env_dir = std::getenv("SPINEL_UI_DIR"); env_dir && *env_dir) {
        fs::path p(env_dir);
        if (fs::exists(p / "index.html", ec)) {
            return "file://" + fs::absolute(p / "index.html").string() + page_query;
        }
    }
    std::vector<fs::path> candidates;
    if (fs::path exe = fs::read_symlink("/proc/self/exe", ec); !ec && !exe.empty()) {
        candidates.push_back(exe.parent_path().parent_path() / "share/spinel-shell/ui");
    }
    candidates.emplace_back("/usr/local/share/spinel-shell/ui");
    candidates.emplace_back("/usr/share/spinel-shell/ui");
    candidates.push_back(fs::current_path() / "ui");
    for (const fs::path &cand : candidates) {
        if (fs::exists(cand / "index.html", ec)) {
            return "file://" + fs::absolute(cand / "index.html").string() + page_query;
        }
    }
    return "file://" + fs::absolute(fs::path("/usr/share/spinel-shell/ui/index.html")).string() + page_query;
}

void on_script_message(WebKitUserContentManager *, JSCValue *value, gpointer user_data);

void on_webview_load_failed(WebKitWebView *, WebKitLoadEvent, gchar *uri, GError *err, gpointer) {
    std::string msg = std::string("WebKit load-failed (") + (uri ? uri : "") + "): " + (err ? err->message : "unknown");
    std::fprintf(stderr, "[spinel-webui] %s\n", msg.c_str());
    append_app_log("[WebKit] " + msg);
}

void on_web_process_terminated(WebKitWebView *, WebKitWebProcessTerminationReason reason, gpointer user_data) {
    auto *state = static_cast<AppState *>(user_data);
    std::string msg = "WebKitWebProcess 渲染进程异常终止 (reason=" + std::to_string(static_cast<int>(reason)) + ")";
    std::fprintf(stderr, "[spinel-webui] %s\n", msg.c_str());
    append_app_log("[WebKit] " + msg);
    if (reason == WEBKIT_WEB_PROCESS_CRASHED && !std::getenv("WEBKIT_DISABLE_DMABUF_RENDERER")) {
        fs::path cache_dir = fs::path(home_dir()) / ".cache/spinelos";
        std::error_code ec;
        fs::create_directories(cache_dir, ec);
        write_text_file((cache_dir / "webkit-no-dmabuf").string(), "1\n");
    }
    if (state && !state->shutting_down.load()) {
        open_native_log_window(state, msg + "。可查看下方日志与环境参数定位原因。");
    }
}

WebKitWebView *create_configured_webview(AppState *state) {
    static bool cache_configured = false;
    if (!cache_configured) {
        if (WebKitWebContext *def_ctx = webkit_web_context_get_default()) {
            webkit_web_context_set_cache_model(def_ctx, WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);
        }
        cache_configured = true;
    }

    WebKitWebView *web = WEBKIT_WEB_VIEW(webkit_web_view_new());

    ThemeSpec active = get_active_theme();
    GdkRGBA bg = active.is_light
        ? GdkRGBA{0.945f, 0.961f, 0.976f, 1.0f}
        : GdkRGBA{0.031f, 0.043f, 0.071f, 1.0f};
    webkit_web_view_set_background_color(web, &bg);

    WebKitSettings *settings = webkit_web_view_get_settings(web);
    webkit_settings_set_enable_javascript(settings, TRUE);
    webkit_settings_set_allow_file_access_from_file_urls(settings, TRUE);

    const char *wlr_renderer = std::getenv("WLR_RENDERER");
    bool sw_mode = collect_telemetry().low_fx ||
                   (wlr_renderer && std::string(wlr_renderer) == "pixman");
    webkit_settings_set_hardware_acceleration_policy(
        settings,
        sw_mode ? WEBKIT_HARDWARE_ACCELERATION_POLICY_NEVER
                : WEBKIT_HARDWARE_ACCELERATION_POLICY_ALWAYS
    );

    WebKitUserContentManager *ucm = webkit_web_view_get_user_content_manager(web);
    g_signal_connect(ucm, "script-message-received::sysbridge", G_CALLBACK(on_script_message), state);
    webkit_user_content_manager_register_script_message_handler(ucm, "sysbridge", nullptr);

    g_signal_connect(web, "load-failed", G_CALLBACK(on_webview_load_failed), state);
    g_signal_connect(web, "web-process-terminated", G_CALLBACK(on_web_process_terminated), state);

    return web;
}

gboolean on_app_window_close_request(GtkWindow *win, gpointer user_data) {
    auto *ctx = static_cast<AppWindowSlotCtx *>(user_data);
    if (ctx && ctx->state) {
        if (win == ctx->state->installer_win && ctx->state->install_running.load()) {
            gtk_widget_set_visible(GTK_WIDGET(win), FALSE);
            return TRUE;  // Keep alive while disk installation runs
        }
    }
    return FALSE;  // Destroy window & reclaim RAM
}

void on_app_window_destroy(GtkWidget *, gpointer user_data) {
    auto *ctx = static_cast<AppWindowSlotCtx *>(user_data);
    if (ctx) {
        if (ctx->state && ctx->view_slot == &ctx->state->settings_view) {
            stop_audio_tests(ctx->state);
        }
        if (ctx->state && ctx->view_slot == &ctx->state->drop_view) {
            if (g_drop_timer_id) {
                g_source_remove(g_drop_timer_id);
                g_drop_timer_id = 0;
            }
            g_phone_drop.stop();
        }
        if (ctx->state && ctx->view_slot == &ctx->state->surface_view) {
            if (!ctx->state->surface_submitted && !ctx->state->active_surface_id.empty()) {
                std::string sid = ctx->state->active_surface_id;
                std::string tok = spinel::ai::read_agent_bus_admin_token();
                std::string req = "{\"id\":\"surf-close\",\"client\":\"webui\",\"method\":\"surface.resolve\","
                                  "\"params\":{\"id\":\"" + json_escape(sid) + "\","
                                  "\"action_id\":\"cancel\",\"cancelled\":true,\"values\":{},"
                                  "\"admin_token\":\"" + json_escape(tok) + "\"}}";
                std::string resp;
                spinel::ai::call_agent_bus_socket(spinel::ai::agent_bus_socket_path(), req, resp, 800);
                spinel::ai::remove_surface_file(sid);
            }
            ctx->state->active_surface_id.clear();
            ctx->state->pending_intent_query.clear();
            ctx->state->surface_submitted = false;
        }
        if (ctx->win_slot) *ctx->win_slot = nullptr;
        if (ctx->view_slot) *ctx->view_slot = nullptr;
        store_views_changed(ctx->state);
        delete ctx;
    }
    malloc_trim(0);
}

void ensure_app_window(AppState *state,
                       GtkWindow **win_slot,
                       WebKitWebView **view_slot,
                       const char *title,
                       const std::string &query,
                       int width,
                       int height) {
    if (!*win_slot) {
        GtkWindow *win = GTK_WINDOW(gtk_application_window_new(g_app));
        gtk_window_set_title(win, title);
        gtk_window_set_default_size(win, width, height);

        auto *ctx = new AppWindowSlotCtx{state, win_slot, view_slot};
        g_signal_connect(win, "close-request", G_CALLBACK(on_app_window_close_request), ctx);
        g_signal_connect(win, "destroy", G_CALLBACK(on_app_window_destroy), ctx);

        WebKitWebView *view = create_configured_webview(state);
        gtk_window_set_child(win, GTK_WIDGET(view));
        std::string uri = resolve_ui_uri(query);
        std::fprintf(stderr, "[spinel-webui] Opening app window: %s -> %s\n", title, uri.c_str());
        webkit_web_view_load_uri(view, uri.c_str());

        *win_slot = win;
        *view_slot = view;
    }
    gtk_widget_set_visible(GTK_WIDGET(*win_slot), TRUE);
    gtk_window_present(*win_slot);
}

void open_games_window(AppState *state) {
    ensure_app_window(state, &state->games_win, &state->games_view,
                      "Spinel 游戏中心", "?mode=games", 1040, 680);
    push_theme_state(state);
    push_perf_config(state);
    push_steam_library(state);
    push_desktop_apps(state);
    push_storage_caches(state);
}

void open_settings_window(AppState *state, const std::string &tab) {
    bool existed = (state->settings_win != nullptr);
    ensure_app_window(state, &state->settings_win, &state->settings_view,
                      "Spinel OS 系统设置", "?mode=settings&tab=" + tab, 960, 660);
    if (existed) {
        eval_js(state->settings_view, "window.__spinelOpenSettings && window.__spinelOpenSettings(\"" + json_escape(tab) + "\");");
    }
    push_theme_state(state);
    push_wallpaper_pref(state);
}

void open_installer_window(AppState *state) {
    bool existed = (state->installer_win != nullptr);
    ensure_app_window(state, &state->installer_win, &state->installer_view,
                      "安装 Spinel OS 到硬盘", "?mode=installer", 860, 660);
    if (existed) {
        push_theme_state(state);
        push_installer_env(state);
    }
}

void open_store_window(AppState *state, const std::string &focus_id = "") {
    bool existed = (state->store_win != nullptr);
    std::string query = focus_id.empty() ? "?mode=store" : ("?mode=store&focus=" + focus_id);
    ensure_app_window(state, &state->store_win, &state->store_view,
                      "Spinel 应用中心", query, 1020, 680);
    if (existed) {
        if (!focus_id.empty()) {
            eval_js(state->store_view, "window.__spinelFocusStoreApp && window.__spinelFocusStoreApp(\"" + json_escape(focus_id) + "\");");
        }
        push_theme_state(state);
        push_desktop_apps(state);
        push_store_catalog(state);
    }
}

void open_welcome_window(AppState *state) {
    bool existed = (state->welcome_win != nullptr);
    ensure_app_window(state, &state->welcome_win, &state->welcome_view,
                      "欢迎使用 Spinel OS", "?mode=welcome", 820, 620);
    if (existed) {
        push_theme_state(state);
        push_telemetry_to_view(state->welcome_view);
        push_desktop_apps(state);
        push_welcome_status(state);
    }
}

void open_doctor_window(AppState *state) {
    bool existed = (state->doctor_win != nullptr);
    ensure_app_window(state, &state->doctor_win, &state->doctor_view,
                      "Spinel Doctor · 系统全链路健康体检", "?mode=doctor", 880, 640);
    if (existed) {
        push_theme_state(state);
        push_doctor_report(state);
    }
}

void open_monitor_window(AppState *state, const std::string &tab) {
    bool is_mcp_logs = (tab == "logs:mcp");
    std::string clean_tab = (tab == "logs" || is_mcp_logs) ? "logs" : "procs";
    std::string query = "?mode=monitor&tab=" + clean_tab + (is_mcp_logs ? "&source=mcp" : "");
    bool existed = (state->monitor_win != nullptr);
    ensure_app_window(state, &state->monitor_win, &state->monitor_view,
                      "系统监视器 · Spinel Monitor", query, 1020, 680);
    if (existed) {
        eval_js(state->monitor_view,
                "window.__spinelOpenMonitor && window.__spinelOpenMonitor('" + clean_tab + "'" +
                    (is_mcp_logs ? ",'mcp'" : "") + ");");
    }
    push_theme_state(state);
    push_telemetry_to_view(state->monitor_view);
}

void push_phone_drop_state(AppState *state) {
    if (!state || !state->drop_view) return;
    std::string payload = g_phone_drop.snapshot_json();
    eval_js(state->drop_view,
            "window.__spinelDropState && window.__spinelDropState(" + payload + ");");
}

void emit_drop_feedback(AppState *state, bool ok, const std::string &msg) {
    if (!state || !state->drop_view) return;
    eval_js(state->drop_view,
            "window.__spinelDropFeedback && window.__spinelDropFeedback(" +
                std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
}

std::vector<std::string> parse_drop_share_paths(const std::string &payload) {
    std::vector<std::string> out;
    std::string trimmed = trim_copy(payload);
    if (trimmed.empty()) return out;
    if (trimmed.find('\n') == std::string::npos && trimmed.rfind("drop:", 0) != 0) {
        out.push_back(trimmed);
        return out;
    }
    std::istringstream iss(payload);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("drop:share:", 0) == 0) {
            std::string p = trim_copy(line.substr(11));
            if (!p.empty()) out.push_back(p);
        } else if (line.rfind("path=", 0) == 0) {
            std::string p = trim_copy(line.substr(5));
            if (!p.empty()) out.push_back(p);
        }
    }
    return out;
}

void open_drop_window(AppState *state, const std::string &payload) {
    if (!state) return;
    bool existed = (state->drop_win != nullptr);
    g_phone_drop.set_on_file_received([](const spinel::drop::ReceivedFile &rf) {
        if (has_executable("notify-send")) {
            spawn_argv_detached({
                "notify-send",
                "-a", "手机快传",
                "收到来自手机的文件",
                rf.name + "（已保存到 " + rf.path + "）"
            });
        }
    });
    if (!g_phone_drop.snapshot().running) {
        g_phone_drop.start();
    }
    for (const auto &p : parse_drop_share_paths(payload)) {
        g_phone_drop.add_shared_file(p);
    }

    ensure_app_window(state, &state->drop_win, &state->drop_view,
                      "手机快传 · Spinel Drop", "?mode=drop", 920, 650);
    if (g_drop_timer_id == 0) {
        g_drop_timer_id = g_timeout_add_seconds(1, +[](gpointer d) -> gboolean {
            auto *st = static_cast<AppState *>(d);
            if (!st || st->shutting_down.load() || !st->drop_view) {
                g_drop_timer_id = 0;
                return G_SOURCE_REMOVE;
            }
            push_phone_drop_state(st);
            return G_SOURCE_CONTINUE;
        }, state);
    }
    if (existed) {
        push_theme_state(state);
        push_phone_drop_state(state);
    }
}

void handle_drop_action(AppState *state, const std::string &action, const std::string &payload) {
    if (!state) return;
    if (action == "state") {
        if (!g_phone_drop.snapshot().running) {
            g_phone_drop.start();
        }
        push_theme_state(state);
        push_phone_drop_state(state);
        return;
    }
    if (action == "toggle") {
        if (g_phone_drop.snapshot().running) {
            g_phone_drop.stop();
        } else {
            g_phone_drop.start();
        }
        push_phone_drop_state(state);
        return;
    }
    if (action == "regen-token") {
        g_phone_drop.regenerate_token();
        push_phone_drop_state(state);
        emit_drop_feedback(state, true, "已刷新访问口令与二维码，旧链接已失效。");
        return;
    }
    if (action == "select-ip") {
        g_phone_drop.set_selected_ip(payload);
        push_phone_drop_state(state);
        return;
    }
    if (action == "remove-shared") {
        g_phone_drop.remove_shared_file(payload);
        push_phone_drop_state(state);
        return;
    }
    if (action == "clear-shared") {
        g_phone_drop.clear_shared_files();
        push_phone_drop_state(state);
        return;
    }
    if (action == "open-dir") {
        std::string dir = g_phone_drop.snapshot().save_dir;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (has_executable("spinel-files")) {
            spawn_argv_detached({"spinel-files", dir});
        } else {
            spawn_argv_detached({"xdg-open", dir});
        }
        return;
    }
    if (action == "open-received") {
        auto snap = g_phone_drop.snapshot();
        for (const auto &rf : snap.received_files) {
            if (rf.id == payload) {
                if (has_executable("xdg-open")) {
                    spawn_argv_detached({"xdg-open", rf.path});
                } else if (has_executable("spinel-files")) {
                    spawn_argv_detached({"spinel-files", fs::path(rf.path).parent_path().string()});
                }
                return;
            }
        }
        emit_drop_feedback(state, false, "未找到该文件记录，可能已被移动或清理。");
        return;
    }
    if (action == "send-text") {
        std::string txt = payload;
        if (txt.rfind("drop:send-text\n", 0) == 0) {
            size_t pos = txt.find("text=");
            txt = (pos != std::string::npos) ? txt.substr(pos + 5) : "";
        }
        txt = trim_copy(txt);
        if (txt.empty()) return;
        g_phone_drop.add_pc_text(txt);
        push_phone_drop_state(state);
        emit_drop_feedback(state, true, "文本已发送至手机页面。");
        return;
    }
    if (action == "send-clipboard") {
        if (!has_executable("wl-paste")) {
            emit_drop_feedback(state, false, "未找到 wl-paste，无法读取系统剪贴板。");
            return;
        }
        std::string clip_out;
        int rc = 1;
        if (!run_argv_capture({"wl-paste", "--no-newline"}, clip_out, rc) || rc != 0 || trim_copy(clip_out).empty()) {
            emit_drop_feedback(state, false, "当前系统剪贴板没有可发送的文本。");
            return;
        }
        g_phone_drop.add_pc_text(clip_out);
        push_phone_drop_state(state);
        emit_drop_feedback(state, true, "已将当前剪贴板文本发送到手机。");
        return;
    }
    if (action == "copy-text") {
        std::string txt = g_phone_drop.get_message_text(payload);
        if (txt.empty()) return;
        if (has_executable("wl-copy")) {
            std::string out;
            int rc = 1;
            if (run_argv_stdin_capture({"wl-copy"}, txt, out, rc) && rc == 0) {
                emit_drop_feedback(state, true, "已复制到电脑剪贴板。");
                return;
            }
        }
        emit_drop_feedback(state, false, "复制到剪贴板失败。");
        return;
    }
    if (action == "pick-files") {
        GtkFileDialog *dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dlg, "选择要发送到手机的图片或文件");
        gtk_file_dialog_open_multiple(dlg, state->drop_win, nullptr,
            +[](GObject *src, GAsyncResult *res, gpointer data) {
                auto *st = static_cast<AppState *>(data);
                GListModel *model = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(src), res, nullptr);
                if (model) {
                    guint n = g_list_model_get_n_items(model);
                    int added = 0;
                    for (guint i = 0; i < n; ++i) {
                        GFile *f = G_FILE(g_list_model_get_item(model, i));
                        if (f) {
                            char *path = g_file_get_path(f);
                            if (path && *path && g_phone_drop.add_shared_file(path)) ++added;
                            g_free(path);
                            g_object_unref(f);
                        }
                    }
                    g_object_unref(model);
                    if (st && !st->shutting_down.load()) {
                        push_phone_drop_state(st);
                        if (added > 0) {
                            emit_drop_feedback(st, true, "已添加 " + std::to_string(added) + " 个文件到发送列表，手机扫码即可下载。");
                        }
                    }
                }
            }, state);
        g_object_unref(dlg);
        return;
    }
    if (action == "pick-dir") {
        GtkFileDialog *dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dlg, "选择手机上传文件的保存目录");
        std::string cur = g_phone_drop.snapshot().save_dir;
        std::error_code ec;
        GFile *init_folder = g_file_new_for_path(
            fs::is_directory(cur, ec) ? cur.c_str() : home_dir().c_str());
        gtk_file_dialog_set_initial_folder(dlg, init_folder);
        g_object_unref(init_folder);
        gtk_file_dialog_select_folder(dlg, state->drop_win, nullptr,
            +[](GObject *src, GAsyncResult *res, gpointer data) {
                auto *st = static_cast<AppState *>(data);
                GFile *folder = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(src), res, nullptr);
                if (folder) {
                    char *path = g_file_get_path(folder);
                    if (path && *path) {
                        g_phone_drop.set_save_dir(path);
                    }
                    g_free(path);
                    g_object_unref(folder);
                    if (st && !st->shutting_down.load()) {
                        push_phone_drop_state(st);
                        emit_drop_feedback(st, true, "已更新接收保存目录。");
                    }
                }
            }, state);
        g_object_unref(dlg);
        return;
    }
}

void resolve_surface_on_bus(const std::string &sid,
                            const std::string &action_id,
                            bool cancelled,
                            const std::string &values_json) {
    if (sid.empty()) return;
    std::string tok = spinel::ai::read_agent_bus_admin_token();
    std::string req = "{\"id\":\"surf-res\",\"client\":\"webui\",\"method\":\"surface.resolve\","
                      "\"params\":{\"id\":\"" + json_escape(sid) + "\","
                      "\"action_id\":\"" + json_escape(action_id) + "\","
                      "\"cancelled\":" + std::string(cancelled ? "true" : "false") + ","
                      "\"values\":" + (values_json.empty() ? "{}" : values_json) + ","
                      "\"admin_token\":\"" + json_escape(tok) + "\"}}";
    std::string resp;
    spinel::ai::call_agent_bus_socket(spinel::ai::agent_bus_socket_path(), req, resp, 1200);
    spinel::ai::remove_surface_file(sid);
}

void push_ai_engine_state(AppState *s) {
    if (!s || !s->settings_view) return;
    auto cfg = spinel::ai::load_ai_engine_config();
    auto skills = spinel::ai::load_intent_skills();
    std::string js_payload = spinel::ai::serialize_ai_engine_state_json(cfg, skills);
    eval_js(s->settings_view, "window.__spinelAiEngineState && window.__spinelAiEngineState(" + js_payload + ");");
}

void open_surface_window(AppState *state, const std::string &surface_id) {
    if (!state) return;
    std::string sid = trim_copy(surface_id);
    if (!spinel::ai::is_valid_surface_id(sid)) {
        append_app_log("[Surface] 忽略无效 surface_id: " + sid);
        return;
    }
    std::string raw_json;
    spinel::ai::SurfaceSpec spec;
    std::string err;
    if (!spinel::ai::read_surface_file(sid, raw_json) ||
        !spinel::ai::parse_and_validate_surface_json(raw_json, spec, err)) {
        append_app_log("[Surface] 无法读取瞬态界面载荷: " + sid + " (" + err + ")");
        return;
    }

    state->active_surface_id = spec.id;
    state->pending_intent_query.clear();
    state->surface_submitted = false;
    bool existed = (state->surface_win != nullptr);
    ensure_app_window(state, &state->surface_win, &state->surface_view,
                      spec.title.empty() ? "Spinel AI 瞬态界面" : spec.title.c_str(),
                      "?mode=surface&id=" + spec.id, 760, 580);
    if (state->surface_win && !spec.title.empty()) {
        gtk_window_set_title(state->surface_win, spec.title.c_str());
    }
    push_theme_state(state);
    if (existed && state->surface_view) {
        std::string canonical = spinel::ai::serialize_surface_json(spec);
        eval_js(state->surface_view, "window.__spinelSurfaceLoad && window.__spinelSurfaceLoad(" + canonical + ");");
    }
}

void handle_surface_get(AppState *state, const std::string &surface_id) {
    if (!state || !state->surface_view) return;
    push_theme_state(state);
    std::string sid = trim_copy(surface_id);
    if (sid.empty() || sid == "active") {
        sid = state->active_surface_id;
    }
    if (sid.empty()) {
        if (!state->pending_intent_query.empty()) {
            eval_js(state->surface_view,
                    "window.__spinelSurfaceLoading && window.__spinelSurfaceLoading(\"" +
                        json_escape(state->pending_intent_query) + "\");");
        }
        return;
    }
    std::string raw_json;
    spinel::ai::SurfaceSpec spec;
    std::string err;
    if (spinel::ai::read_surface_file(sid, raw_json) &&
        spinel::ai::parse_and_validate_surface_json(raw_json, spec, err)) {
        state->active_surface_id = spec.id;
        if (state->surface_win && !spec.title.empty()) {
            gtk_window_set_title(state->surface_win, spec.title.c_str());
        }
        eval_js(state->surface_view,
                "window.__spinelSurfaceLoad && window.__spinelSurfaceLoad(" +
                    spinel::ai::serialize_surface_json(spec) + ");");
    } else {
        eval_js(state->surface_view,
                "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(false,\"瞬态界面载荷已过期或不存在\");");
    }
}

void run_intent_action(AppState *state, const std::string &query, const std::string &mode) {
    if (!state) return;
    if (mode == "demo") {
        spinel::ai::SurfaceSpec demo = spinel::ai::build_demo_surface_spec();
        std::string saved_path;
        if (spinel::ai::write_surface_file(demo, saved_path)) {
            open_surface_window(state, demo.id);
        }
        return;
    }
    if (mode == "handoff") {
        spinel::ai::SurfaceSpec spec = spinel::ai::build_handoff_surface_spec(
            query, "已从 Alt+Space 快速转交 · 准备写入 Task Inbox");
        std::string saved_path;
        if (spinel::ai::write_surface_file(spec, saved_path)) {
            open_surface_window(state, spec.id);
        }
        return;
    }
    if (mode == "sandbox-diff") {
        bool is_async = (query == "async");
        std::string sid, err;
        if (spinel::ai::present_sandbox_merge_surface(is_async, &sid, &err)) {
            if (!is_async && !sid.empty()) open_surface_window(state, sid);
        }
        return;
    }

    // "ask" mode: show loading strip immediately and stream DeepSeek SSE events off-thread.
    state->active_surface_id.clear();
    state->pending_intent_query = query;
    state->surface_submitted = false;
    bool existed = (state->surface_win != nullptr);
    ensure_app_window(state, &state->surface_win, &state->surface_view,
                      "Spinel AI 瞬态助手", "?mode=surface&loading=1", 760, 580);
    if (state->surface_win) {
        gtk_window_set_title(state->surface_win, "Spinel AI 瞬态助手");
    }
    push_theme_state(state);
    if (existed && state->surface_view) {
        eval_js(state->surface_view,
                "window.__spinelSurfaceLoading && window.__spinelSurfaceLoading(\"" +
                    json_escape(query) + "\");");
    }

    struct IntentStreamMsg {
        AppState *state = nullptr;
        std::string query;
        spinel::ai::IntentStreamEvent ev;
    };

    struct IntentJobResult {
        AppState *state = nullptr;
        std::string query;
        spinel::ai::SurfaceSpec spec;
        bool ok = false;
        std::string err;
    };

    std::thread([state, query]() {
        auto *res = new IntentJobResult{state, query, {}, false, ""};
        res->ok = spinel::ai::dispatch_intent_to_surface_stream(
            query,
            {},
            [state, query](const spinel::ai::IntentStreamEvent &ev) {
                auto *msg = new IntentStreamMsg{state, query, ev};
                g_idle_add(+[](gpointer data) -> gboolean {
                    std::unique_ptr<IntentStreamMsg> m(static_cast<IntentStreamMsg *>(data));
                    if (!m || !m->state || m->state->shutting_down.load()) return G_SOURCE_REMOVE;
                    if (!m->state->surface_win || m->state->pending_intent_query != m->query) {
                        return G_SOURCE_REMOVE;
                    }
                    if (!m->state->surface_view) return G_SOURCE_REMOVE;

                    std::ostringstream js;
                    js << "window.__spinelSurfaceStream && window.__spinelSurfaceStream({"
                       << "\"stage\":\"" << json_escape(m->ev.stage) << "\","
                       << "\"status_text\":\"" << json_escape(m->ev.status_text) << "\","
                       << "\"skill_id\":\"" << json_escape(m->ev.skill_id) << "\","
                       << "\"model\":\"" << json_escape(m->ev.model) << "\","
                       << "\"bytes_received\":" << m->ev.bytes_received << ","
                       << "\"blocks_ready\":" << m->ev.blocks_ready << ","
                       << "\"reasoning_tail\":\"" << json_escape(m->ev.reasoning_tail) << "\"";
                    if (!m->ev.partial_surface_json.empty()) {
                        js << ",\"partial\":" << m->ev.partial_surface_json;
                    }
                    js << "});";
                    eval_js(m->state->surface_view, js.str());
                    return G_SOURCE_REMOVE;
                }, msg);
            },
            res->spec,
            res->err);
        g_idle_add(+[](gpointer data) -> gboolean {
            std::unique_ptr<IntentJobResult> job(static_cast<IntentJobResult *>(data));
            if (!job || !job->state || job->state->shutting_down.load()) {
                return G_SOURCE_REMOVE;
            }
            if (!job->state->surface_win || job->state->pending_intent_query != job->query) {
                return G_SOURCE_REMOVE;
            }
            if (!job->ok) {
                job->state->pending_intent_query.clear();
                if (job->state->surface_view) {
                    eval_js(job->state->surface_view,
                            "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(false,\"" +
                                json_escape(job->err) + "\");");
                }
                return G_SOURCE_REMOVE;
            }
            std::string saved_path;
            spinel::ai::write_surface_file(job->spec, saved_path);
            job->state->active_surface_id = job->spec.id;
            job->state->pending_intent_query.clear();
            job->state->surface_submitted = false;
            if (!job->spec.title.empty()) {
                gtk_window_set_title(job->state->surface_win, job->spec.title.c_str());
            }
            if (job->state->surface_view) {
                eval_js(job->state->surface_view,
                        "window.__spinelSurfaceLoad && window.__spinelSurfaceLoad(" +
                            spinel::ai::serialize_surface_json(job->spec) + ");");
            }
            return G_SOURCE_REMOVE;
        }, res);
    }).detach();
}

void handle_surface_submit(AppState *state, const std::string &payload) {
    if (!state) return;
    std::string sid = state->active_surface_id;
    std::string action_id;
    std::string cmd;
    bool cancelled = false;
    std::string values_json = "{}";

    std::string trimmed = trim_copy(payload);
    if (!trimmed.empty() && trimmed.front() == '{') {
        spinel::ai::json_parse_object_str(trimmed, [&](const std::string &k, const std::string &v, const std::string &raw) {
            if (k == "id" && !trim_copy(v).empty()) sid = trim_copy(v);
            else if (k == "action_id") action_id = trim_copy(v);
            else if (k == "cmd") cmd = trim_copy(v);
            else if (k == "cancelled") cancelled = spinel::ai::json_scalar_bool(v, false);
            else if (k == "values" && !raw.empty() && raw.front() == '{') values_json = raw;
        });
    } else {
        std::istringstream iss(payload);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim_copy(line.substr(0, eq));
            std::string v = trim_copy(line.substr(eq + 1));
            if (k == "id" && !v.empty()) sid = v;
            else if (k == "action_id") action_id = v;
            else if (k == "cmd") cmd = v;
            else if (k == "cancelled") cancelled = (v == "true" || v == "1");
            else if (k == "values" && !v.empty() && v.front() == '{') values_json = v;
        }
    }

    spinel::ai::SurfaceSpec stored_spec;
    std::string stored_raw;
    std::string parse_err;
    bool has_stored = (!sid.empty() &&
                       spinel::ai::read_surface_file(sid, stored_raw) &&
                       spinel::ai::parse_and_validate_surface_json(stored_raw, stored_spec, parse_err));

    if (!cancelled && cmd == "batch:apply") {
        if (!has_stored || stored_spec.batch_plan_json.empty()) {
            if (state->surface_view) {
                eval_js(state->surface_view,
                        "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(false,\"当前瞬态卡片不包含批处理计划\");");
            }
            return;
        }
        std::string undo_id, summary, b_err;
        if (!spinel::ai::execute_file_batch_plan(stored_spec.batch_plan_json, undo_id, summary, b_err)) {
            if (state->surface_view) {
                eval_js(state->surface_view,
                        "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(false,\"" +
                            json_escape(b_err) + "\");");
            }
            return;
        }
        state->surface_submitted = true;
        resolve_surface_on_bus(sid, action_id, false, values_json);
        state->active_surface_id.clear();
        if (state->surface_view) {
            eval_js(state->surface_view,
                    "window.__spinelSurfaceBatchDone && window.__spinelSurfaceBatchDone(\"" +
                        json_escape(undo_id) + "\",\"" + json_escape(summary) + "\");");
        }
        return;
    }

    if (!cancelled && cmd == "sandbox:merge") {
        if (!has_stored || stored_spec.sandbox_merge_json.empty()) {
            if (state->surface_view) {
                eval_js(state->surface_view,
                        "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(false,\"当前卡片不包含沙箱产物合入清单\");");
            }
            return;
        }
        std::vector<std::string> candidate_paths;
        spinel::ai::json_parse_array_str(stored_spec.sandbox_merge_json, [&](const std::string &elem) {
            std::string p = trim_copy(elem);
            if (p.size() >= 2 && p.front() == '"' && p.back() == '"') {
                std::string unq;
                size_t sp_pos = 0;
                if (spinel::ai::json_parse_string(p, sp_pos, unq) && !unq.empty()) {
                    candidate_paths.push_back(std::move(unq));
                }
            } else if (!p.empty()) {
                candidate_paths.push_back(std::move(p));
            }
        });

        std::map<std::string, std::string> vmap;
        spinel::ai::json_parse_flat_object(values_json, vmap);
        bool take_snap = spinel::ai::json_scalar_bool(vmap.count("take_snapshot") ? vmap["take_snapshot"] : "true", true);
        bool prune_sb = spinel::ai::json_scalar_bool(vmap.count("prune_sandbox") ? vmap["prune_sandbox"] : "false", false);

        std::vector<std::string> selected_paths;
        for (size_t i = 0; i < candidate_paths.size(); ++i) {
            std::string key = "pick_" + std::to_string(i);
            bool picked = vmap.count(key) ? spinel::ai::json_scalar_bool(vmap[key], false) : false;
            if (picked) selected_paths.push_back(candidate_paths[i]);
        }
        if (selected_paths.empty()) {
            if (state->surface_view) {
                eval_js(state->surface_view,
                        "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(false,\"请至少勾选 1 个需要合入宿主机的文件\");");
            }
            return;
        }

        if (take_snap) {
            std::string snap_json, snap_err;
            (void)spinel::ai::create_guarded_snapshot("合入平行沙箱产物前检查点", snap_json, snap_err);
        }

        SandboxMergeResult mres = merge_sandbox_artifacts(selected_paths, "", "", true, prune_sb);
        if (!mres.ok) {
            if (state->surface_view) {
                eval_js(state->surface_view,
                        "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(false,\"" +
                            json_escape(mres.error) + "\");");
            }
            return;
        }
        state->surface_submitted = true;
        resolve_surface_on_bus(sid, action_id, false, values_json);
        state->active_surface_id.clear();
        if (state->surface_view) {
            eval_js(state->surface_view,
                    "window.__spinelSurfaceBatchDone && window.__spinelSurfaceBatchDone(\"" +
                        json_escape(mres.merge_id) + "\",\"" + json_escape(mres.summary) + "\");");
        }
        return;
    }

    state->surface_submitted = true;
    resolve_surface_on_bus(sid, action_id, cancelled, values_json);
    state->active_surface_id.clear();
    state->pending_intent_query.clear();

    if (!cancelled && !cmd.empty()) {
        if (cmd == "handoff") {
            std::string t_title = has_stored && !stored_spec.handoff_title.empty()
                                      ? stored_spec.handoff_title
                                      : (has_stored && !stored_spec.title.empty() ? stored_spec.title : "AI 瞬态转交任务");
            std::string t_notes = has_stored && !stored_spec.handoff_notes.empty()
                                      ? stored_spec.handoff_notes
                                      : (values_json != "{}" ? ("用户填写参数: " + values_json) : "");
            std::string bus_req = "{\"id\":\"surf-handoff\",\"client\":\"webui\",\"method\":\"todo.create\","
                                  "\"params\":{\"title\":\"" + json_escape(t_title) + "\","
                                  "\"notes\":\"" + json_escape(t_notes) + "\","
                                  "\"priority\":\"normal\"}}";
            std::string bus_resp;
            if (!spinel::ai::call_agent_bus_socket(spinel::ai::agent_bus_socket_path(), bus_req, bus_resp, 800)) {
                spinel::ai::AgentTaskItem created;
                spinel::ai::create_task(t_title, "", "", "normal", t_notes, created);
            }
            open_settings_window(state, "perms");
        } else if (spinel::ai::is_safe_surface_ipc_cmd(cmd)) {
            if (cmd.rfind("files:open:", 0) == 0) {
                spawn_argv_detached({"spinel-files", cmd.substr(11)});
            } else if (cmd == "sys:free-memory") {
                handle_shell_command(state, "monitor:memory-clean");
            } else {
                handle_shell_command(state, cmd);
            }
        }
    }

    if (state->surface_win) {
        gtk_window_close(state->surface_win);
    }
}

void handle_batch_undo(AppState *state, const std::string &undo_id) {
    std::string summary, err;
    bool ok = (undo_id.rfind("sbmerge-", 0) == 0)
        ? undo_sandbox_merge(undo_id, summary, err)
        : spinel::ai::undo_last_file_batch(undo_id, summary, err);
    if (state && state->surface_view) {
        eval_js(state->surface_view,
                "window.__spinelSurfaceFeedback && window.__spinelSurfaceFeedback(" +
                    std::string(ok ? "true" : "false") + ",\"" + json_escape(ok ? summary : err) + "\");");
    }
    if (state && state->settings_view) {
        eval_js(state->settings_view,
                "window.__spinelAiEngineFeedback && window.__spinelAiEngineFeedback(" +
                    std::string(ok ? "true" : "false") + ",\"" + json_escape(ok ? summary : err) + "\");");
    }
}

void push_guide_state(AppState *s) {
    if (!s || !s->guide_view) return;
    auto cfg = spinel::ai::load_ai_engine_config();
    auto skills = spinel::ai::load_intent_skills();
    std::ostringstream payload;
    payload << "{"
            << "\"engine\":" << spinel::ai::serialize_ai_engine_state_json(cfg, skills) << ","
            << "\"mcp_clients\":" << spinel::ai::serialize_mcp_clients_status_json() << ","
            << "\"dismissed\":" << (is_ai_guide_dismissed() ? "true" : "false")
            << "}";
    eval_js(s->guide_view, "window.__spinelGuideState && window.__spinelGuideState(" + payload.str() + ");");
}

void open_guide_window(AppState *state) {
    if (!state) return;
    ensure_app_window(state, &state->guide_win, &state->guide_view,
                      "Spinel AI 助手 · 亮点演示与快速上手", "?mode=guide", 920, 680);
    push_theme_state(state);
    push_guide_state(state);
}

void close_guide_window(AppState *state, bool persist_dismiss) {
    if (persist_dismiss) {
        fs::path p = fs::path(home_dir()) / ".config/spinelos/ai_guide_dismissed";
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        write_text_file(p.string(), "dismissed=1\n");
    }
    if (state && state->guide_win) {
        gtk_window_close(state->guide_win);
    }
}

void handle_ai_engine_action(AppState *state, const std::string &op, const std::string &payload) {
    if (!state) return;
    if (op == "guide_status") {
        push_guide_state(state);
        return;
    }
    if (op == "get") {
        push_ai_engine_state(state);
        push_guide_state(state);
        return;
    }

    spinel::ai::AiEngineConfig cfg = spinel::ai::load_ai_engine_config();
    bool has_api_key_field = false;
    bool clear_key = false;
    std::string new_key;

    auto apply_kv = [&](const std::string &k, const std::string &v) {
        if (k == "enabled") cfg.enabled = (v == "true" || v == "1");
        else if (k == "preset" && !v.empty()) cfg.preset = v;
        else if (k == "api_base" && !v.empty()) cfg.api_base = v;
        else if (k == "model" && !v.empty()) cfg.model = v;
        else if (k == "clear_key") clear_key = (v == "true" || v == "1");
        else if (k == "api_key") {
            std::string tv = trim_copy(v);
            if (!tv.empty()) {
                has_api_key_field = true;
                new_key = tv;
            }
        } else if (k == "timeout_ms") {
            long long t = std::strtoll(v.c_str(), nullptr, 10);
            if (t >= 3000 && t <= 120000) cfg.timeout_ms = static_cast<int>(t);
        }
    };

    std::string trimmed = trim_copy(payload);
    if (!trimmed.empty() && trimmed.front() == '{') {
        spinel::ai::json_parse_object_str(trimmed, [&](const std::string &k, const std::string &v, const std::string &) {
            apply_kv(k, v);
        });
    } else {
        std::istringstream iss(payload);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            apply_kv(trim_copy(line.substr(0, eq)), trim_copy(line.substr(eq + 1)));
        }
    }

    if (clear_key) {
        cfg.api_key.clear();
        has_api_key_field = true;
    } else if (has_api_key_field) {
        cfg.api_key = new_key;
    }

    if (op == "save") {
        std::string err;
        bool ok = spinel::ai::save_ai_engine_config(cfg, has_api_key_field, err);
        if (state->settings_view) {
            std::string msg = ok ? "AI 意图引擎配置已安全保存（凭证以 0600 单独存储）" : err;
            eval_js(state->settings_view,
                    "window.__spinelAiEngineFeedback && window.__spinelAiEngineFeedback(" +
                        std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
        }
        push_ai_engine_state(state);
        push_guide_state(state);
        return;
    }

    if (op == "test") {
        struct ProbeResult {
            AppState *state = nullptr;
            bool ok = false;
            std::string msg;
        };
        std::thread([state, cfg]() {
            auto *res = new ProbeResult{state, false, ""};
            res->ok = spinel::ai::test_ai_engine_connection(cfg, res->msg);
            g_idle_add(+[](gpointer data) -> gboolean {
                std::unique_ptr<ProbeResult> r(static_cast<ProbeResult *>(data));
                if (r && r->state && !r->state->shutting_down.load() && r->state->settings_view) {
                    eval_js(r->state->settings_view,
                            "window.__spinelAiEngineFeedback && window.__spinelAiEngineFeedback(" +
                                std::string(r->ok ? "true" : "false") + ",\"" + json_escape(r->msg) + "\");");
                }
                return G_SOURCE_REMOVE;
            }, res);
        }).detach();
    }
}

void on_script_message(WebKitUserContentManager *, JSCValue *value, gpointer user_data) {
    auto *state = static_cast<AppState *>(user_data);
    if (!jsc_value_is_string(value)) return;
    g_autofree char *msg = jsc_value_to_string(value);
    if (msg) {
        handle_shell_command(state, msg);
    }
}

#else

std::string resolve_webui_bin() {
    std::error_code ec;
    fs::path self_dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
    if (!self_dir.empty() && fs::exists(self_dir / "spinel-webui", ec)) {
        return (self_dir / "spinel-webui").string();
    }
    return has_executable("spinel-webui") ? "spinel-webui" : "";
}

void launch_webui_cmd(const std::string &cmd) {
    std::string bin = resolve_webui_bin();
    if (bin.empty()) {
        append_app_log("[Shell] 未找到 spinel-webui 可执行文件，无法打开: " + cmd);
        return;
    }
    spawn_argv_detached({bin, cmd});
}

void open_games_window(AppState *) { launch_webui_cmd("games:open"); }
void open_store_window(AppState *, const std::string &focus_id = "") {
    launch_webui_cmd(focus_id.empty() ? "store:open" : ("store:open:" + focus_id));
}
void open_installer_window(AppState *) { launch_webui_cmd("installer:open"); }
void open_settings_window(AppState *, const std::string &tab) {
    launch_webui_cmd("settings:open:" + tab);
}
void open_welcome_window(AppState *) { launch_webui_cmd("welcome:open"); }
void open_doctor_window(AppState *) { launch_webui_cmd("doctor:open"); }
void open_monitor_window(AppState *, const std::string &tab) {
    std::string arg = (tab == "logs:mcp") ? "logs:mcp" : (tab == "logs" ? "logs" : "procs");
    launch_webui_cmd("monitor:open:" + arg);
}
void open_drop_window(AppState *, const std::string &payload) {
    launch_webui_cmd(payload.empty() ? "drop:open" : payload);
}
void open_surface_window(AppState *, const std::string &surface_id) {
    std::string sid = trim_copy(surface_id);
    if (!sid.empty()) launch_webui_cmd("surface:open:" + sid);
}
void open_guide_window(AppState *) { launch_webui_cmd("guide:open"); }
void run_intent_action(AppState *, const std::string &query, const std::string &mode) {
    if (mode == "demo") launch_webui_cmd("ai:surface-demo");
    else if (mode == "handoff") launch_webui_cmd("intent:handoff:" + query);
    else if (mode == "sandbox-diff") {
        bool is_async = (query == "async");
        std::string sid, err;
        if (spinel::ai::present_sandbox_merge_surface(is_async, &sid, &err)) {
            if (!is_async && !sid.empty()) launch_webui_cmd("surface:open:" + sid);
        }
    }
    else launch_webui_cmd("intent:ask:" + query);
}

#endif  // SPINEL_HAS_WEBKIT

void push_all_telemetry(AppState *state) {
#if SPINEL_HAS_WEBKIT
    if (state->games_win && gtk_widget_get_visible(GTK_WIDGET(state->games_win))) {
        push_telemetry_to_view(state->games_view);
    }
    if (state->store_win && gtk_widget_get_visible(GTK_WIDGET(state->store_win))) {
        push_telemetry_to_view(state->store_view);
    }
    if (state->settings_win && gtk_widget_get_visible(GTK_WIDGET(state->settings_win))) {
        push_telemetry_to_view(state->settings_view);
    }
    if (state->welcome_win && gtk_widget_get_visible(GTK_WIDGET(state->welcome_win))) {
        push_telemetry_to_view(state->welcome_view);
        push_welcome_status(state);
    }
    if (state->doctor_win && gtk_widget_get_visible(GTK_WIDGET(state->doctor_win))) {
        push_telemetry_to_view(state->doctor_view);
    }
    if (state->monitor_win && gtk_widget_get_visible(GTK_WIDGET(state->monitor_win))) {
        push_telemetry_to_view(state->monitor_view);
    }
#else
    native_shell_sync_telemetry(state);
#endif
}

void confirm_power_action(AppState *state, bool is_shutdown) {
    native_shell_set_cc_visible(state, false);
    spinel_show_confirm(
        nullptr,
        is_shutdown ? "确定要关闭 Spinel OS 电源吗？" : "确定要立即重启系统吗？",
        is_shutdown ? "关机前请确认正在运行的游戏或文档已保存。" : "重启会关闭所有打开的窗口与应用。",
        is_shutdown ? "确定关机" : "确定重启",
        SpinelDialogTone::Danger,
        [is_shutdown](bool confirmed) {
            if (!confirmed) return;
            append_app_log(is_shutdown ? "[Power] 用户确认关机 (systemctl poweroff)" : "[Power] 用户确认重启 (systemctl reboot)");
            spawn_argv_detached({"systemctl", is_shutdown ? "poweroff" : "reboot"});
        });
}

gboolean on_telemetry_tick(gpointer user_data) {
    auto *state = static_cast<AppState *>(user_data);
    push_all_telemetry(state);
#if !SPINEL_HAS_WEBKIT
    static unsigned s_hostd_tick = 0;
    if (state && !state->sandbox_shell_mode && !state->shutting_down.load()) {
        // Supervise spinel-sandbox hostd at tick 1 (~3s) and every ~15s thereafter so a transient crash auto-recovers.
        if ((s_hostd_tick % 5u) == 0u) {
            RelayConfig rcfg = load_relay_config();
            if ((rcfg.allow_remote || rcfg.allow_host_remote) &&
                !rcfg.server_addr.empty() && !rcfg.account.empty() && !rcfg.token.empty() &&
                !is_relay_hostd_running()) {
                append_app_log("[RelayHostd] watchdog detected hostd inactive; respawning");
                ensure_relay_hostd_running(true);
            }
        }
        ++s_hostd_tick;
    }
#endif
    return G_SOURCE_CONTINUE;
}

#if SPINEL_HAS_WEBKIT

void register_webui_actions(GtkApplication *app, AppState *state) {
    GSimpleAction *sync_theme = g_simple_action_new("sync-theme", nullptr);
    g_signal_connect(sync_theme, "activate", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        push_theme_state(static_cast<AppState *>(d));
    }), state);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(sync_theme));
    g_object_unref(sync_theme);

    GSimpleAction *sync_perf = g_simple_action_new("sync-perf", nullptr);
    g_signal_connect(sync_perf, "activate", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        push_perf_config(static_cast<AppState *>(d));
    }), state);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(sync_perf));
    g_object_unref(sync_perf);
}

int on_webui_command_line(GtkApplication *app, GApplicationCommandLine *cmdline, gpointer user_data) {
    auto *state = static_cast<AppState *>(user_data);
    if (!g_app) {
        g_app = app;
        ensure_steam_play_preconfig();
        register_webui_actions(app, state);
        g_timeout_add_seconds(3, on_telemetry_tick, state);
    }

    int argc = 0;
    gchar **argv = g_application_command_line_get_arguments(cmdline, &argc);
    std::string cmd = (argc >= 2 && argv && argv[1]) ? argv[1] : "games:open";
    handle_shell_command(state, cmd);
    if (argv) g_strfreev(argv);
    return 0;
}

void on_webui_activate(GtkApplication *app, gpointer user_data) {
    auto *state = static_cast<AppState *>(user_data);
    if (!g_app) {
        g_app = app;
        ensure_steam_play_preconfig();
        register_webui_actions(app, state);
        g_timeout_add_seconds(3, on_telemetry_tick, state);
    }
    open_games_window(state);
}

#else

void register_shell_actions(GtkApplication *app, AppState *state) {
    auto add_act = [&](const char *name, GCallback cb) {
        GSimpleAction *act = g_simple_action_new(name, nullptr);
        g_signal_connect(act, "activate", cb, state);
        g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(act));
        g_object_unref(act);
    };
    add_act("sync-theme", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        native_shell_sync_theme(static_cast<AppState *>(d));
    }));
    add_act("sync-dock", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        native_shell_sync_dock(static_cast<AppState *>(d));
    }));
    add_act("sync-clock", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        native_shell_sync_clock(static_cast<AppState *>(d));
    }));
    add_act("sync-perf", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        native_shell_sync_perf(static_cast<AppState *>(d));
    }));
    add_act("sync-desktop", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        auto *state = static_cast<AppState *>(d);
        native_shell_sync_desktop(state);
        native_shell_sync_windows(state);
    }));
    add_act("sync-telemetry", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        push_all_telemetry(static_cast<AppState *>(d));
    }));
    add_act("toggle-launcher", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer d) {
        native_shell_toggle_launcher(static_cast<AppState *>(d));
    }));
    GSimpleAction *switcher_act = g_simple_action_new("switcher", G_VARIANT_TYPE_STRING);
    g_signal_connect(switcher_act, "activate", G_CALLBACK(+[](GSimpleAction *, GVariant *param, gpointer d) {
        const char *dir = param ? g_variant_get_string(param, nullptr) : nullptr;
        bool prev = (dir && std::string(dir) == "prev");
        native_shell_step_switcher(static_cast<AppState *>(d), prev);
    }), state);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(switcher_act));
    g_object_unref(switcher_act);
    GSimpleAction *osd_act = g_simple_action_new("osd", G_VARIANT_TYPE_STRING);
    g_signal_connect(osd_act, "activate", G_CALLBACK(+[](GSimpleAction *, GVariant *param, gpointer d) {
        const char *op = param ? g_variant_get_string(param, nullptr) : nullptr;
        if (op && *op) {
            trigger_media_osd(static_cast<AppState *>(d), op);
        }
    }), state);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(osd_act));
    g_object_unref(osd_act);
    GSimpleAction *sandbox_act = g_simple_action_new("sync-sandbox", G_VARIANT_TYPE_STRING);
    g_signal_connect(sandbox_act, "activate", G_CALLBACK(+[](GSimpleAction *, GVariant *param, gpointer d) {
        const char *act = param ? g_variant_get_string(param, nullptr) : nullptr;
        native_shell_sync_sandbox(static_cast<AppState *>(d), (act && *act) ? act : "sync");
    }), state);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(sandbox_act));
    g_object_unref(sandbox_act);
}

void on_activate(GtkApplication *app, gpointer user_data) {
    static bool activated_once = false;
    if (activated_once) return;
    activated_once = true;
    auto *state = static_cast<AppState *>(user_data);
    g_app = app;
    ensure_steam_play_preconfig();
    register_shell_actions(app, state);

    if (state->sandbox_shell_mode) {
        init_native_shell(app, state);
        init_window_tracker(state);
        g_timeout_add_seconds(3, on_telemetry_tick, state);
        return;
    }

    init_native_shell(app, state);
    init_window_tracker(state);
    start_gamepad_hotkey_listener(state);
    start_clipboard_watcher();

    g_timeout_add_seconds(3, on_telemetry_tick, state);
    if (is_live_iso_env() || !is_welcome_completed() || (!is_ai_guide_dismissed() && !has_configured_ai_api_key_fast())) {
        g_timeout_add(1800, +[](gpointer d) -> gboolean {
            auto *st = static_cast<AppState *>(d);
            if (!st || st->shutting_down.load()) {
                return G_SOURCE_REMOVE;
            }
            if (is_live_iso_env()) {
                launch_webui_cmd("installer:open");
            } else if (!is_welcome_completed()) {
                launch_webui_cmd("welcome:open");
            } else if (!is_ai_guide_dismissed() && !has_configured_ai_api_key_fast()) {
                launch_webui_cmd("guide:open");
            }
            return G_SOURCE_REMOVE;
        }, state);
    }
}

#endif  // SPINEL_HAS_WEBKIT

}  // namespace

#if SPINEL_HAS_WEBKIT
void init_native_shell(GtkApplication *, AppState *) {}
void shutdown_native_shell(AppState *) {}
void native_shell_sync_telemetry(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-telemetry"); }
void native_shell_sync_windows(AppState *) {}
void native_shell_sync_workspaces(AppState *) {}
void native_shell_sync_desktop(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-desktop"); }
void native_shell_sync_wallpaper(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-theme"); }
void native_shell_sync_theme(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-theme"); }
void native_shell_sync_dock(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-dock"); }
void native_shell_sync_clock(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-clock"); }
void native_shell_sync_perf(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-perf"); }
void native_shell_toggle_cc(AppState *) {}
void native_shell_set_cc_visible(AppState *, bool) {}
void native_shell_toggle_launcher(AppState *) { notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "toggle-launcher"); }
void native_shell_open_launcher_with_prefix(AppState *, const std::string &) {}
void native_shell_sync_sandbox(AppState *, const std::string &action) {
    notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "sync-sandbox", false,
                       action.empty() ? "sync" : action.c_str());
}
void native_shell_step_switcher(AppState *, bool prev) {
    notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "switcher", false, prev ? "prev" : "next");
}
void native_shell_show_osd(AppState *, const std::string &, int, bool) {}
void native_shell_notify_launching(AppState *, const std::string &) {}
void native_shell_finish_launching(AppState *, const std::string &) {}
#endif

void handle_shell_command(AppState *state, const std::string &cmd) {
    if (!state) return;

    IpcHostActions actions;
    actions.open_games = open_games_window;
    actions.open_store = open_store_window;
    actions.open_installer = open_installer_window;
    actions.open_settings = open_settings_window;
    actions.open_welcome = open_welcome_window;
    actions.open_guide = open_guide_window;
    actions.open_doctor = open_doctor_window;
    actions.open_monitor = open_monitor_window;
    actions.open_drop = open_drop_window;
    actions.open_surface = open_surface_window;
    actions.run_intent = run_intent_action;
    actions.push_all_telemetry = push_all_telemetry;
    actions.confirm_power = confirm_power_action;
    actions.open_dual_boot = +[](AppState *) {
        spawn_argv_logged({"/usr/local/bin/spinel-windows-setup"}, "双系统管理");
    };
#if !SPINEL_HAS_WEBKIT
    actions.confirm_windows = dual_boot::confirm_windows;
#endif

#if SPINEL_HAS_WEBKIT
    actions.surface_get = handle_surface_get;
    actions.surface_submit = handle_surface_submit;
    actions.batch_undo = handle_batch_undo;
    actions.ai_engine_action = handle_ai_engine_action;
    actions.drop_action = handle_drop_action;
    actions.close_welcome = +[](AppState *s) {
        if (s && s->welcome_win) gtk_window_close(s->welcome_win);
    };
    actions.close_guide = close_guide_window;
    actions.store_refresh = +[](AppState *s) {
        push_desktop_apps(s);
        push_store_catalog(s);
    };
    actions.store_action = start_store_action;
    actions.store_cancel = cancel_store_action;
    actions.store_launch = launch_store_app;
    actions.installer_scan = push_installer_env;
    actions.installer_start = start_disk_install;
    actions.pick_wallpaper = +[](AppState *s) {
        GtkFileDialog *dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dlg, "选择自定义桌面壁纸图片");
        GtkFileFilter *flt = gtk_file_filter_new();
        gtk_file_filter_set_name(flt, "图片文件 (PNG / JPG / WebP)");
        gtk_file_filter_add_mime_type(flt, "image/png");
        gtk_file_filter_add_mime_type(flt, "image/jpeg");
        gtk_file_filter_add_mime_type(flt, "image/webp");
        GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
        g_list_store_append(filters, flt);
        gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
        gtk_file_dialog_set_default_filter(dlg, flt);
        g_object_unref(flt);
        g_object_unref(filters);

        fs::path pic_dir = fs::path(home_dir()) / "Pictures";
        std::error_code ec;
        GFile *init_folder = g_file_new_for_path(
            fs::is_directory(pic_dir, ec) ? pic_dir.c_str() : home_dir().c_str());
        gtk_file_dialog_set_initial_folder(dlg, init_folder);
        g_object_unref(init_folder);

        gtk_file_dialog_open(dlg, s->settings_win, nullptr,
            +[](GObject *src, GAsyncResult *res, gpointer data) {
                auto *st = static_cast<AppState *>(data);
                GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, nullptr);
                if (file) {
                    char *path = g_file_get_path(file);
                    if (path && *path && st && !st->shutting_down.load()) {
                        set_custom_wallpaper_image(st, path);
                    }
                    g_free(path);
                    g_object_unref(file);
                }
            }, s);
        g_object_unref(dlg);
    };
    actions.pick_offline_ota = +[](AppState *s) {
        GtkFileDialog *dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dlg, "选择 Spinel OS 离线更新包 (.tar.zst)");
        GtkFileFilter *flt = gtk_file_filter_new();
        gtk_file_filter_set_name(flt, "Spinel OS 离线更新包 (*.tar.zst, *.tar)");
        gtk_file_filter_add_pattern(flt, "*.tar.zst");
        gtk_file_filter_add_pattern(flt, "*.tar");
        GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
        g_list_store_append(filters, flt);
        gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
        gtk_file_dialog_set_default_filter(dlg, flt);
        g_object_unref(flt);
        g_object_unref(filters);

        fs::path dl_dir = fs::path(home_dir()) / "Downloads";
        std::error_code ec;
        GFile *init_folder = g_file_new_for_path(
            fs::is_directory(dl_dir, ec) ? dl_dir.c_str() : home_dir().c_str());
        gtk_file_dialog_set_initial_folder(dlg, init_folder);
        g_object_unref(init_folder);

        GtkWindow *parent_win = s->settings_win ? s->settings_win : s->store_win;
        gtk_file_dialog_open(dlg, parent_win, nullptr,
            +[](GObject *src, GAsyncResult *res, gpointer data) {
                auto *st = static_cast<AppState *>(data);
                GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, nullptr);
                if (file) {
                    char *path = g_file_get_path(file);
                    if (path && *path && st && !st->shutting_down.load()) {
                        std::string js = "window.__spinelStartOfflineOta && window.__spinelStartOfflineOta(\"" +
                                         json_escape(path) + "\");";
                        if (st->settings_view) eval_js(st->settings_view, js);
                        if (st->store_view) eval_js(st->store_view, js);
                    }
                    g_free(path);
                    g_object_unref(file);
                }
            }, s);
        g_object_unref(dlg);
    };
    actions.pick_ime_dict = +[](AppState *s) {
        GtkFileDialog *dlg = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dlg, "选择要导入的输入法词库 (.dict.yaml / .scel / .tsv)");
        GtkFileFilter *flt = gtk_file_filter_new();
        gtk_file_filter_set_name(flt, "词库文件 (*.dict.yaml, *.scel, *.tsv, *.txt)");
        gtk_file_filter_add_pattern(flt, "*.yaml");
        gtk_file_filter_add_pattern(flt, "*.yml");
        gtk_file_filter_add_pattern(flt, "*.scel");
        gtk_file_filter_add_pattern(flt, "*.tsv");
        gtk_file_filter_add_pattern(flt, "*.txt");
        GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
        g_list_store_append(filters, flt);
        gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
        gtk_file_dialog_set_default_filter(dlg, flt);
        g_object_unref(flt);
        g_object_unref(filters);

        fs::path dl_dir = fs::path(home_dir()) / "Downloads";
        std::error_code ec;
        GFile *init_folder = g_file_new_for_path(
            fs::is_directory(dl_dir, ec) ? dl_dir.c_str() : home_dir().c_str());
        gtk_file_dialog_set_initial_folder(dlg, init_folder);
        g_object_unref(init_folder);

        gtk_file_dialog_open(dlg, s->settings_win, nullptr,
            +[](GObject *src, GAsyncResult *res, gpointer data) {
                auto *st = static_cast<AppState *>(data);
                GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, nullptr);
                if (!file) return;
                char *raw_path = g_file_get_path(file);
                g_object_unref(file);
                if (!raw_path || !*raw_path || !st || st->shutting_down.load()) {
                    g_free(raw_path);
                    return;
                }
                std::string path(raw_path);
                g_free(raw_path);
                if (st->settings_view) {
                    eval_js(st->settings_view, "window.__spinelImeFeedback?.(true,\"正在解析并编译词库，请稍候…\");");
                }
                std::thread([st, path]() {
                    struct ImportUiPayload {
                        AppState *state;
                        bool ok;
                        std::string message;
                    };
                    std::string summary, error;
                    const bool ok = import_ime_dict_pack(path, summary, error);
                    auto *payload = new ImportUiPayload{st, ok, ok ? summary : error};
                    g_idle_add(+[](gpointer d) -> gboolean {
                        auto *p = static_cast<ImportUiPayload *>(d);
                        if (p->state && !p->state->shutting_down.load()) {
                            if (p->state->settings_view) {
                                eval_js(p->state->settings_view,
                                        std::string("window.__spinelImeFeedback?.(") +
                                        (p->ok ? "true" : "false") + ",\"" + json_escape(p->message) + "\");");
                            }
                            push_ime_dict_state(p->state);
                        }
                        delete p;
                        return G_SOURCE_REMOVE;
                    }, payload);
                }).detach();
            }, s);
        g_object_unref(dlg);
    };
#else
    actions.notify_webui_sync = +[](const char *action) {
        notify_dbus_action("org.spinelos.webui", "/org/spinelos/webui", action);
    };
    actions.push_windows = push_windows_to_ui;
    actions.window_toggle = toggle_or_activate_window;
    actions.window_maximize = toggle_maximize_tracked_window;
    actions.window_minimize = minimize_tracked_window;
    actions.window_close = close_tracked_window;
    actions.window_quit = +[](uint64_t wid) { quit_tracked_window_app(wid); };
    actions.workspace_switch = +[](int idx1) { activate_tracked_workspace(idx1 - 1); };
    actions.workspace_step = +[](int delta) { step_tracked_workspace(delta); };
#endif

    dispatch_ipc_command(state, cmd, actions);
}

int main(int argc, char **argv) {
#if !SPINEL_HAS_WEBKIT
    auto in_sandbox_env = []() {
        const char *sb = std::getenv("SPINEL_SANDBOX_SHELL");
        return sb && std::string(sb) == "1";
    };
    if (argc > 1 && std::string(argv[1]) == "--clip-hook") {
        return run_clipboard_hook_from_stdin();
    }
    if (argc > 1 && (std::string(argv[1]) == "--sandbox-launcher" ||
                     (std::string(argv[1]) == "--launcher" && in_sandbox_env()))) {
        notify_dbus_action("org.spinelos.shell.sandbox", "/org/spinelos/shell/sandbox", "toggle-launcher", true);
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--launcher") {
        notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "toggle-launcher", true);
        return 0;
    }
    if (argc > 1 && (std::string(argv[1]) == "--sandbox-switcher" ||
                     (std::string(argv[1]) == "--switcher" && in_sandbox_env()))) {
        const char *dir = (argc > 2 && argv[2] && std::string(argv[2]) == "prev") ? "prev" : "next";
        notify_dbus_action("org.spinelos.shell.sandbox", "/org/spinelos/shell/sandbox", "switcher", true, dir);
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--switcher") {
        const char *dir = (argc > 2 && argv[2] && std::string(argv[2]) == "prev") ? "prev" : "next";
        notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "switcher", true, dir);
        return 0;
    }
    if (argc > 2 && std::string(argv[1]) == "--osd") {
        notify_dbus_action("org.spinelos.shell", "/org/spinelos/shell", "osd", true, argv[2]);
        return 0;
    }
    bool sandbox_mode = in_sandbox_env();
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string(argv[i]) == "--sandbox") {
            sandbox_mode = true;
            break;
        }
    }
#endif
    ensure_display_env();
    const char *wlr = std::getenv("WLR_RENDERER");
    bool is_pixman = (wlr && std::string(wlr) == "pixman");
#if !SPINEL_HAS_WEBKIT
    // Keep spinel-shell permanently on Cairo (including lazy GtkPopover surfaces)
    // so GTK 4.24 never selects its broken default Vulkan backend on Skylake/Gen9.
    // Pass the preferred hardware renderer to child GTK4 apps via SPINEL_CHILD_GSK_RENDERER.
    const char *prev_gsk = std::getenv("GSK_RENDERER");
    const bool low_fx = collect_telemetry().low_fx;
    setenv("GSK_RENDERER", "cairo", 1);
    gtk_init();
    if (!sandbox_mode && !is_pixman && !low_fx) {
        std::string child_gsk = (prev_gsk && *prev_gsk && std::string(prev_gsk) != "cairo")
            ? std::string(prev_gsk)
            : std::string("gl");
        setenv("SPINEL_CHILD_GSK_RENDERER", child_gsk.c_str(), 1);
    } else {
        unsetenv("SPINEL_CHILD_GSK_RENDERER");
    }
#else
    if (is_pixman) {
        setenv("GSK_RENDERER", "cairo", 0);
        setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);
        setenv("WEBKIT_DISABLE_COMPOSITING_MODE", "1", 0);
    } else if (collect_telemetry().low_fx) {
        setenv("GSK_RENDERER", "cairo", 0);
        setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);
        setenv("WEBKIT_DISABLE_COMPOSITING_MODE", "1", 0);
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 0);
    } else {
        const char *cur_gsk = std::getenv("GSK_RENDERER");
        if (!cur_gsk || !*cur_gsk || std::string(cur_gsk) == "cairo") {
            setenv("GSK_RENDERER", "gl", 1);
        }
        std::error_code dmabuf_ec;
        const bool dmabuf_fallback = fs::exists(fs::path(home_dir()) / ".cache/spinelos/webkit-no-dmabuf", dmabuf_ec);
        const char *force_no_dmabuf = std::getenv("SPINEL_FORCE_NO_DMABUF");
        if (is_live_iso_env() || dmabuf_fallback || (force_no_dmabuf && std::string(force_no_dmabuf) == "1")) {
            setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 1);
        }
    }
#endif

    sync_process_proxy_env();
#if !SPINEL_HAS_WEBKIT
    if (!sandbox_mode) {
        spawn_argv_detached({"dbus-update-activation-environment", "--systemd", "XDG_CURRENT_DESKTOP=SpinelOS:GNOME"});
    }
#endif

#if SPINEL_HAS_WEBKIT
    spinel_ui_main_thread_id() = std::this_thread::get_id();
    // Heap-allocated so long-running detached worker threads (>2s shutdown wait)
    // never write into popped stack memory during final process exit.
    auto *state_holder = new AppState();
    AppState &state = *state_holder;
    g_active_app_state = &state;
    set_spawn_early_exit_handler(on_spawn_early_exit);
    GtkApplication *app = gtk_application_new("org.spinelos.webui", G_APPLICATION_HANDLES_COMMAND_LINE);
    state.app = app;
    g_signal_connect(app, "command-line", G_CALLBACK(on_webui_command_line), &state);
    g_signal_connect(app, "activate", G_CALLBACK(on_webui_activate), &state);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    state.shutting_down.store(true);
    set_spawn_early_exit_handler(nullptr);
    g_active_app_state = nullptr;
    stop_audio_tests(&state);
    shutdown_store_tasks(&state);
    wait_all_async_tasks(2000);
    g_object_unref(app);
    return status;
#else
    spinel_ui_main_thread_id() = std::this_thread::get_id();
    ThemeSpec startup_theme = get_active_theme();
    if (!sandbox_mode) {
        sync_labwc_window_theme(startup_theme.is_light);
        ensure_input_defaults(startup_theme.is_light);
    }
    ensure_terminal_defaults(startup_theme.is_light);
    sync_notification_theme(startup_theme.is_light);

    auto *state_holder = new AppState();
    AppState &state = *state_holder;
    state.sandbox_shell_mode = sandbox_mode;
    g_active_app_state = &state;
    set_spawn_early_exit_handler(on_spawn_early_exit);
    const char *app_id = sandbox_mode ? "org.spinelos.shell.sandbox" : "org.spinelos.shell";
    GtkApplication *app = gtk_application_new(app_id, G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), &state);
    int status = g_application_run(G_APPLICATION(app), 1, argv);
    state.shutting_down.store(true);
    set_spawn_early_exit_handler(nullptr);
    g_active_app_state = nullptr;
    if (!sandbox_mode) {
        stop_clipboard_watcher();
        stop_gamepad_hotkey_listener();
    }
    shutdown_window_tracker();
    shutdown_native_shell(&state);
    wait_all_async_tasks(2000);
    g_object_unref(app);
    return status;
#endif
}
