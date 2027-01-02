#pragma once

#ifndef SPINEL_HAS_WEBKIT
#define SPINEL_HAS_WEBKIT 1
#endif

#include <gtk/gtk.h>
#if SPINEL_HAS_WEBKIT
#include <webkit/webkit.h>
#else
struct _WebKitWebView;
using WebKitWebView = struct _WebKitWebView;
#endif

#include <sys/types.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

struct NativeShellState;
struct StoreSession;

struct AppState {
    GtkApplication *app = nullptr;
    // Pure Native GTK4/Cairo Resident Shell (zero WebKit processes at idle)
    NativeShellState *native = nullptr;

    // Legacy pointers retained as nullptr for callers / optional views
    WebKitWebView *bar_view = nullptr;
    WebKitWebView *desktop_view = nullptr;
    WebKitWebView *dock_view = nullptr;
    GtkWindow *dock_window = nullptr;
    WebKitWebView *cc_view = nullptr;
    GtkWindow *cc_window = nullptr;

    // On-Demand Rich-Content WebKitGTK6 Application Windows (destroyed on close)
    GtkWindow *games_win = nullptr;
    WebKitWebView *games_view = nullptr;

    GtkWindow *settings_win = nullptr;
    WebKitWebView *settings_view = nullptr;

    GtkWindow *installer_win = nullptr;
    WebKitWebView *installer_view = nullptr;

    GtkWindow *store_win = nullptr;
    WebKitWebView *store_view = nullptr;

    GtkWindow *welcome_win = nullptr;
    WebKitWebView *welcome_view = nullptr;

    GtkWindow *doctor_win = nullptr;
    WebKitWebView *doctor_view = nullptr;

    GtkWindow *monitor_win = nullptr;
    WebKitWebView *monitor_view = nullptr;
    bool memory_cleanup_running = false;

    GtkWindow *drop_win = nullptr;
    WebKitWebView *drop_view = nullptr;

    GtkWindow *surface_win = nullptr;
    WebKitWebView *surface_view = nullptr;
    std::string active_surface_id;
    std::string pending_intent_query;
    bool surface_submitted = false;

    GtkWindow *guide_win = nullptr;
    WebKitWebView *guide_view = nullptr;

    std::atomic<bool> install_running{false};
    std::atomic<bool> shutting_down{false};
    std::shared_ptr<StoreSession> store;

    std::atomic<bool> bt_busy{false};
    std::atomic<bool> wifi_busy{false};
    bool sandbox_shell_mode = false;
};

inline std::thread::id &spinel_ui_main_thread_id() {
    static std::thread::id id = std::this_thread::get_id();
    return id;
}

#if SPINEL_HAS_WEBKIT
inline void on_eval_js_done(GObject *source, GAsyncResult *res, gpointer) {
    GError *err = nullptr;
    if (!source || !WEBKIT_IS_WEB_VIEW(source)) return;
    JSCValue *val = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), res, &err);
    if (val) g_object_unref(val);
    if (err) {
        std::fprintf(stderr, "[spinel-webui] eval_js error: %s\n", err->message ? err->message : "unknown");
        g_error_free(err);
    }
    if (GTK_IS_WIDGET(source) && gtk_widget_get_realized(GTK_WIDGET(source))) {
        gtk_widget_queue_draw(GTK_WIDGET(source));
    }
}

struct DeferredEvalJs {
    GWeakRef view_ref{};
    std::string script;

    DeferredEvalJs(WebKitWebView *v, std::string s) : script(std::move(s)) {
        g_weak_ref_init(&view_ref, v);
    }
    ~DeferredEvalJs() {
        g_weak_ref_clear(&view_ref);
    }
};

inline void eval_js(WebKitWebView *view, const std::string &script) {
    if (!view) return;
    if (std::this_thread::get_id() != spinel_ui_main_thread_id()) {
        auto *ctx = new DeferredEvalJs(view, script);
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<DeferredEvalJs> c(static_cast<DeferredEvalJs *>(d));
            g_autoptr(WebKitWebView) v = WEBKIT_WEB_VIEW(g_weak_ref_get(&c->view_ref));
            if (v && WEBKIT_IS_WEB_VIEW(v)) {
                webkit_web_view_evaluate_javascript(
                    v, c->script.c_str(), -1, nullptr, nullptr, nullptr, on_eval_js_done, nullptr
                );
            }
            return G_SOURCE_REMOVE;
        }, ctx);
        return;
    }
    if (!WEBKIT_IS_WEB_VIEW(view)) return;
    webkit_web_view_evaluate_javascript(
        view, script.c_str(), -1, nullptr, nullptr, nullptr, on_eval_js_done, nullptr
    );
}
#else
inline void eval_js(WebKitWebView *, const std::string &) {}
#endif

void handle_shell_command(AppState *state, const std::string &cmd);
