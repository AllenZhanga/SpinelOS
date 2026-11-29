#include "system_control.hpp"
#include "common.hpp"
#include "default_apps.hpp"
#include <sstream>

void push_default_apps(AppState *state) {
    if (!state || !state->settings_view) return;
    std::ostringstream json;
    json << "[";
    bool first = true;
    for (const auto &type : spinel::defaults::types()) {
        const auto item = spinel::defaults::query(type);
        if (!first) json << ',';
        first = false;
        json << "{\"id\":\"" << json_escape(type.id) << "\",\"label\":\"" << json_escape(type.label)
             << "\",\"group\":\"" << json_escape(type.group) << "\",\"current_id\":\"" << json_escape(item.current_id)
             << "\",\"current_name\":\"" << json_escape(item.current_name) << "\",\"mixed\":" << (item.mixed ? "true" : "false") << ",\"apps\":[";
        for (size_t i = 0; i < item.apps.size(); ++i) {
            if (i) json << ',';
            json << "{\"id\":\"" << json_escape(item.apps[i].id) << "\",\"name\":\"" << json_escape(item.apps[i].name) << "\"}";
        }
        json << "]}";
    }
    json << "]";
    eval_js(state->settings_view, "window.__spinelDefaultApps?.(" + json.str() + ");");
}
void set_default_app(AppState *state, const std::string &type, const std::string &app) {
    std::string error;
    const bool ok = spinel::defaults::set(type, app, error);
    if (!ok) append_app_log("[Defaults] " + error);
    if (state && state->settings_view) eval_js(state->settings_view,
        "window.__spinelDefaultAppsFeedback?.(" + std::string(ok ? "true" : "false") + ",\"" +
        json_escape(ok ? "默认应用已更新。" : error) + "\");");
    push_default_apps(state);
}
