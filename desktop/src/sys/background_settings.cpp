#include "background_services.hpp"
#include "system_control.hpp"
#include "common.hpp"
#include "widget_task.hpp"
#include <memory>

namespace {
#if SPINEL_HAS_WEBKIT
void submit(AppState *state, const std::string &kind, const std::string &scope, const std::string &id, const std::string &action) {
    if (!state || !state->settings_view || state->shutting_down.load()) return;
    auto *view = state->settings_view;
    if (g_object_get_data(G_OBJECT(view), "background-query")) return;
    g_object_set_data(G_OBJECT(view), "background-query", GINT_TO_POINTER(1));
    spinel::ui::widget_task<std::string>(GTK_WIDGET(view),
        [kind, scope, id, action](GCancellable *cancel, GError **) -> std::string * {
        bool ok = true; std::string message;
        try {
            if (!action.empty()) {
                if (kind == "autostart" && scope == "user" && (action == "enable" || action == "disable")) {
                    ok = spinel::background::set_autostart(id, action == "enable", message);
                    if (ok) message = "登录启动设置已保存，下次登录生效；当前运行状态保持不变。";
                } else if (kind == "service" || kind == "autostart") {
                    if (scope != "system" && scope != "user") { ok = false; message = "无效的服务范围。"; }
                    else {
                        g_autoptr(GDBusConnection) bus = g_bus_get_sync(scope == "system" ? G_BUS_TYPE_SYSTEM : G_BUS_TYPE_SESSION, cancel, nullptr);
                        ok = spinel::background::change_service(bus, scope,
                            kind == "autostart" ? spinel::background::autostart_unit(id) : id,
                            action, message, cancel, kind == "autostart" ? id : "");
                        if (ok) message = action == "enable" || action == "disable"
                            ? "自动启动设置已保存，当前运行状态保持不变。" : "运行操作已提交，自动启动设置保持不变。";
                    }
                } else { ok = false; message = "此组件受到系统保护。"; }
            }
            auto snapshot = spinel::background::collect(cancel);
            return new std::string(spinel::background::to_json(snapshot, ok, message));
        } catch (const std::exception &error) {
            return new std::string(spinel::background::to_json({}, false, error.what()));
        }
    }, [](GtkWidget *owner, std::string *json, const GError *error) {
        g_object_set_data(G_OBJECT(owner), "background-query", nullptr);
        eval_js(reinterpret_cast<WebKitWebView *>(owner), "window.__spinelBackground?.(" +
            (json ? *json : spinel::background::to_json({}, false, error ? error->message : "读取失败，请重试。")) + ");");
    });
}
#endif
}
void push_background_settings(AppState *state) {
#if SPINEL_HAS_WEBKIT
    submit(state, {}, {}, {}, {});
#else
    (void)state;
#endif
}
void change_background_setting(AppState *state, const std::string &kind, const std::string &scope, const std::string &id, const std::string &action) {
#if SPINEL_HAS_WEBKIT
    submit(state, kind, scope, id, action);
#else
    (void)state; (void)kind; (void)scope; (void)id; (void)action;
#endif
}
