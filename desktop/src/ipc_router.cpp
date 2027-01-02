#include "ipc_router.hpp"
#include "ai/agent_bus.hpp"
#include "ai/agent_perms.hpp"
#include "ai/json_util.hpp"
#include "ai/os_atomics.hpp"
#include "common.hpp"
#include "desktop_apps.hpp"
#include "native_shell.hpp"
#include "sandbox_manager.hpp"
#include "steam_library.hpp"
#include "system_control.hpp"
#include "sys/ime_dict_manager.hpp"
#include "theme_manager.hpp"
#include "ime/control.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

void skip_ws(const std::string &s, size_t &pos) {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) {
        ++pos;
    }
}

bool skip_json_value(const std::string &s, size_t &pos, std::string &raw_slice);

bool parse_json_scalar_or_raw(const std::string &s, size_t &pos, std::string &scalar_str, std::string &raw_slice) {
    skip_ws(s, pos);
    if (pos >= s.size()) return false;
    size_t start = pos;
    char c = s[pos];
    if (c == '"') {
        if (!spinel::ai::json_parse_string(s, pos, scalar_str)) return false;
        raw_slice = s.substr(start, pos - start);
        return true;
    }
    if (c == '{' || c == '[') {
        if (!skip_json_value(s, pos, raw_slice)) return false;
        scalar_str = raw_slice;
        return true;
    }
    while (pos < s.size()) {
        char ch = s[pos];
        if (ch == ',' || ch == '}' || ch == ']' || std::isspace(static_cast<unsigned char>(ch))) {
            break;
        }
        ++pos;
    }
    if (pos == start) return false;
    raw_slice = s.substr(start, pos - start);
    scalar_str = (raw_slice == "null") ? "" : raw_slice;
    return true;
}

bool skip_json_value(const std::string &s, size_t &pos, std::string &raw_slice) {
    skip_ws(s, pos);
    if (pos >= s.size()) return false;
    size_t start = pos;
    char open = s[pos];
    if (open != '{' && open != '[') {
        std::string tmp;
        return parse_json_scalar_or_raw(s, pos, tmp, raw_slice);
    }
    char close = (open == '{') ? '}' : ']';
    int depth = 0;
    bool in_str = false;
    while (pos < s.size()) {
        char ch = s[pos++];
        if (in_str) {
            if (ch == '\\' && pos < s.size()) ++pos;
            else if (ch == '"') in_str = false;
        } else {
            if (ch == '"') in_str = true;
            else if (ch == open) ++depth;
            else if (ch == close) {
                --depth;
                if (depth == 0) {
                    raw_slice = s.substr(start, pos - start);
                    return true;
                }
            }
        }
    }
    return false;
}

bool parse_json_object(const std::string &s, size_t &pos,
                       const std::function<void(const std::string &key, const std::string &val, const std::string &raw_val, size_t val_start)> &on_field) {
    skip_ws(s, pos);
    if (pos >= s.size() || s[pos] != '{') return false;
    ++pos;
    skip_ws(s, pos);
    if (pos < s.size() && s[pos] == '}') {
        ++pos;
        return true;
    }
    while (pos < s.size()) {
        std::string key;
        if (!spinel::ai::json_parse_string(s, pos, key)) return false;
        skip_ws(s, pos);
        if (pos >= s.size() || s[pos] != ':') return false;
        ++pos;
        skip_ws(s, pos);
        size_t val_start = pos;
        std::string val, raw_val;
        if (!parse_json_scalar_or_raw(s, pos, val, raw_val)) return false;
        on_field(key, val, raw_val, val_start);
        skip_ws(s, pos);
        if (pos >= s.size()) return false;
        if (s[pos] == ',') {
            ++pos;
            continue;
        }
        if (s[pos] == '}') {
            ++pos;
            return true;
        }
        return false;
    }
    return false;
}

// Converts dotted JSON RPC method names ("perf.set") to canonical colon form ("perf:set")
// while preserving explicit ':' method names as-is.
std::string normalize_method_name(std::string m) {
    if (m.find(':') == std::string::npos) {
        std::replace(m.begin(), m.end(), '.', ':');
    }
    return m;
}

std::string build_kv_payload(const std::string &head, const std::map<std::string, std::string> &params) {
    std::ostringstream oss;
    oss << head;
    for (const auto &kv : params) {
        oss << '\n' << kv.first << '=' << kv.second;
    }
    return oss.str();
}

std::string arg_or_param(const IpcRequest &req, const std::string &prefix, const std::vector<std::string> &param_keys) {
    if (req.method.rfind(prefix, 0) == 0) {
        return req.method.substr(prefix.size());
    }
    for (const auto &k : param_keys) {
        auto it = req.params.find(k);
        if (it != req.params.end() && !it->second.empty()) {
            return it->second;
        }
    }
    return "";
}

void post_ipc_reply_to_views(AppState *state, const std::string &reply_json) {
    if (!state || reply_json.empty()) return;
    std::string js = "window.__spinelIpcReply && window.__spinelIpcReply(" + reply_json + ");";
    eval_js(state->settings_view, js);
    eval_js(state->games_view, js);
    eval_js(state->store_view, js);
    eval_js(state->installer_view, js);
    eval_js(state->welcome_view, js);
    eval_js(state->doctor_view, js);
    eval_js(state->monitor_view, js);
    eval_js(state->drop_view, js);
    eval_js(state->surface_view, js);
    eval_js(state->guide_view, js);
}

void push_ai_os_state(AppState *s) {
    if (!s || !s->settings_view) return;
    std::string payload;
    // Try live agent_bus in spinel-shell first so active sessions + approvals match Dynamic Island.
    std::string bus_sess, bus_apr, bus_tasks, bus_perms;
    const std::string sock = spinel::ai::agent_bus_socket_path();
    bool live_ok =
        spinel::ai::call_agent_bus_socket(sock, R"({"id":1,"client":"settings","method":"agent.list","params":{"include_proc":false}})", bus_sess, 800) &&
        spinel::ai::call_agent_bus_socket(sock, R"({"id":2,"client":"settings","method":"approval.list","params":{}})", bus_apr, 800) &&
        spinel::ai::call_agent_bus_socket(sock, R"({"id":3,"client":"settings","method":"todo.list","params":{}})", bus_tasks, 800) &&
        spinel::ai::call_agent_bus_socket(sock, R"({"id":4,"client":"settings","method":"perms.get","params":{}})", bus_perms, 800);

    if (live_ok) {
        auto extract_res = [](const std::string &env, const char *def) {
            std::string res_raw = def;
            spinel::ai::json_parse_object_str(env, [&](const std::string &k, const std::string &, const std::string &raw) {
                if (k == "result" && !raw.empty()) res_raw = raw;
            });
            return res_raw;
        };
        payload = "{\"perms\":" + extract_res(bus_perms, "{}") +
                  ",\"sessions\":" + extract_res(bus_sess, "[]") +
                  ",\"approvals\":" + extract_res(bus_apr, "[]") +
                  ",\"tasks\":" + extract_res(bus_tasks, "[]") +
                  ",\"mcp_clients\":" + spinel::ai::serialize_mcp_clients_status_json() + "}";
    } else {
        payload = spinel::ai::build_ai_os_live_snapshot_json();
    }
    eval_js(s->settings_view, "window.__spinelAiState && window.__spinelAiState(" + payload + ");");
}

using HandlerFn = void (*)(AppState *state, const IpcRequest &req, const IpcHostActions &actions);

struct PrefixRoute {
    const char *prefix;
    HandlerFn fn;
};

}  // namespace

bool is_safe_json_rpc_id(const std::string &raw_val) {
    if (raw_val == "null") return true;
    if (raw_val.size() >= 2 && raw_val.front() == '"' && raw_val.back() == '"') return true;
    if (raw_val.empty() || raw_val.size() > 24) return false;
    size_t idx = (raw_val[0] == '-') ? 1 : 0;
    if (idx >= raw_val.size()) return false;
    for (; idx < raw_val.size(); ++idx) {
        if (!std::isdigit(static_cast<unsigned char>(raw_val[idx]))) return false;
    }
    return true;
}

bool parse_ipc_request(const std::string &raw, IpcRequest &out) {
    out = IpcRequest{};
    std::string trimmed = trim_copy(raw);
    if (trimmed.empty()) return false;

    if (trimmed.front() == '{') {
        size_t pos = 0;
        std::string raw_method;
        bool parsed_ok = parse_json_object(trimmed, pos, [&](const std::string &key, const std::string &val, const std::string &raw_val, size_t) {
            if (key == "id") {
                out.has_id = true;
                out.id_json = is_safe_json_rpc_id(raw_val) ? raw_val : "null";
            } else if (key == "method") {
                raw_method = val;
            } else if (key == "params" && !raw_val.empty() && raw_val.front() == '{') {
                size_t ppos = 0;
                parse_json_object(raw_val, ppos, [&](const std::string &pk, const std::string &pv, const std::string &, size_t) {
                    out.params[pk] = pv;
                });
            }
        });
        if (!parsed_ok || raw_method.empty()) {
            return false;
        }
        out.is_json = true;
        out.method = normalize_method_name(raw_method);
        out.legacy_raw = build_kv_payload(out.method, out.params);
        return true;
    }

    out.is_json = false;
    out.legacy_raw = raw;
    auto nl = raw.find('\n');
    out.method = (nl == std::string::npos) ? raw : trim_copy(raw.substr(0, nl));
    if (nl != std::string::npos) {
        std::istringstream iss(raw.substr(nl + 1));
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim_copy(line.substr(0, eq));
            std::string v = line.substr(eq + 1);
            if (!k.empty()) out.params[k] = v;
        }
    }
    return true;
}

bool dispatch_ipc_command(AppState *state,
                          const std::string &raw,
                          const IpcHostActions &actions,
                          std::string *reply_json_out) {
    IpcRequest req;
    if (!parse_ipc_request(raw, req)) {
        if (reply_json_out) {
            *reply_json_out = "{\"ok\":false,\"error\":\"invalid_ipc_request\"}";
        }
        return false;
    }

    if (state && state->sandbox_shell_mode) {
        static const char *kSandboxBlockedExact[] = {
            "store:open", "store:cancel", "games:open", "games:scan", "games:rescan",
            "installer:open", "installer:scan-disks", "installer:start", "welcome:open",
            "welcome:complete",
            "doctor:open", "doctor:run", "cc:toggle", "cc:close",
            "power:reboot", "power:shutdown", "system:lock", "system:suspend",
            "system:idle-lock:on", "system:idle-lock:off", "system:audio-mute-toggle",
            "system:audio-down", "system:audio-up", "dnd:toggle", "wallpaper:clear-image",
            "wallpaper:pick-image", "launch:steam", "launch:steam-gamepadui"
        };
        static const char *kSandboxBlockedPrefix[] = {
            "settings:", "store:", "monitor:", "doctor:", "drop:", "sandbox:", "devices:",
            "relay:", "power:", "steam:", "theme:", "ota:", "wallpaper:builtin:", "system:screenshot"
        };
        bool blocked = false;
        for (const char *ex : kSandboxBlockedExact) {
            if (req.method == ex) {
                blocked = true;
                break;
            }
        }
        if (!blocked) {
            for (const char *pfx : kSandboxBlockedPrefix) {
                if (req.method.rfind(pfx, 0) == 0) {
                    blocked = true;
                    break;
                }
            }
        }
        if (blocked) {
            if (reply_json_out) {
                std::ostringstream rej;
                rej << "{\"id\":" << req.id_json << ",\"ok\":false,\"error\":\"sandbox_mode_restricted\"}";
                *reply_json_out = rej.str();
            }
            return false;
        }
    }

    // Exact match handlers (keyed by canonical command name)
    static const std::unordered_map<std::string, HandlerFn> kExactRoutes = {
        {"launch:steam", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            ensure_steam_play_preconfig();
            launch_steam_client(s);
        }},
        {"launch:steam-gamepadui", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            ensure_steam_play_preconfig();
            launch_steam_gamepadui(s, load_perf_config());
        }},
        {"steam:scan", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_steam_library(s);
            push_storage_caches(s);
        }},
        {"steam:scan-caches", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_storage_caches(s);
        }},
        {"steam:clean-caches", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            clean_storage_caches(s, r.legacy_raw);
        }},
        {"steam:override-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            handle_game_override_command(s, r.legacy_raw, false);
        }},
        {"welcome:open", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_welcome) a.open_welcome(s);
        }},
        {"welcome:complete", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            mark_welcome_completed();
            if (a.close_welcome) a.close_welcome(s);
        }},
        {"ai:quick-action", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_quick_ai) a.open_quick_ai(s);
            else native_shell_open_quick_ai(s);
        }},
        {"launch:terminal", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            std::string term_bin = has_executable("spinel-terminal")
                ? "spinel-terminal"
                : (has_executable("ptyxis") ? "ptyxis" : "foot");
            spawn_argv_logged({term_bin}, "Terminal");
        }},
        {"launch:files", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            open_path_default(home_dir(), "Files:Default");
        }},
        {"desktop:open-folder", +[](AppState *, const IpcRequest &, const IpcHostActions &) {
            std::error_code ec;
            fs::path desk = fs::path(home_dir()) / "Desktop";
            fs::create_directories(desk, ec);
            open_path_default(desk.string(), "DesktopFolder");
        }},
        {"desktop:new-folder", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            std::error_code ec;
            fs::path desk = fs::path(home_dir()) / "Desktop";
            fs::create_directories(desk, ec);
            fs::path target = desk / "新建文件夹";
            int idx = 2;
            while (fs::exists(target, ec) && idx < 100) {
                target = desk / ("新建文件夹 " + std::to_string(idx++));
            }
            fs::create_directory(target, ec);
            native_shell_sync_desktop(s);
        }},
        {"ime:toggle", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            toggle_ime_active_mode(s);
        }},
        {"launch:browser", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (!launch_default_browser() && a.open_store) a.open_store(s, "");
        }},
        {"games:open", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_games) a.open_games(s);
        }},
        {"app:open-location", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            handle_launchpad_app_action(s, r.param("id"), false);
        }},
        {"app:remove-shortcut", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            handle_launchpad_app_action(s, r.param("id"), true);
        }},
        {"store:open", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_store) a.open_store(s, r.param("focus", r.param("id")));
        }},
        {"store:refresh", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.store_refresh) a.store_refresh(s);
        }},
        {"store:install", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "install", r.legacy_raw);
        }},
        {"store:remove", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "remove", r.legacy_raw);
        }},
        {"store:sys-update", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "sys-update", r.legacy_raw);
        }},
        {"store:spinel-ota", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "spinel-ota", r.legacy_raw);
        }},
        {"store:spinel-ota-full", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "spinel-ota-full", r.legacy_raw);
        }},
        {"store:spinel-ota-offline", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "spinel-ota-offline", r.legacy_raw);
        }},
        {"ota:check", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            check_spinelos_ota_async(s);
        }},
        {"ota:pick-offline", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.pick_offline_ota) a.pick_offline_ota(s);
        }},
        {"store:mirror-test", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "mirror-test", r.legacy_raw);
        }},
        {"store:keyring-fix", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "keyring-fix", r.legacy_raw);
        }},
        {"store:svc-start", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "svc-start", r.legacy_raw);
        }},
        {"store:svc-stop", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "svc-stop", r.legacy_raw);
        }},
        {"store:webapp-pin", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "webapp-pin", r.legacy_raw);
        }},
        {"store:webapp-unpin", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.store_action) a.store_action(s, "webapp-unpin", r.legacy_raw);
        }},
        {"store:cancel", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.store_cancel) a.store_cancel(s);
        }},
        {"installer:open", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_installer) a.open_installer(s);
        }},
        {"installer:scan-disks", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.installer_scan) a.installer_scan(s);
        }},
        {"installer:start", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.installer_start) a.installer_start(s, r.legacy_raw);
        }},
        {"logs:native", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            open_native_log_window(s);
        }},
        {"cc:toggle", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_toggle_cc(s);
        }},
        {"cc:close", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
        }},
        {"launcher:toggle", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            native_shell_toggle_launcher(s);
        }},
        {"launcher:open", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            native_shell_toggle_launcher(s);
        }},
        {"wallpaper:clear-image", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            set_custom_wallpaper_image(s, "");
            if (a.notify_webui_sync) a.notify_webui_sync("sync-theme");
        }},
        {"wallpaper:pick-image", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.pick_wallpaper) a.pick_wallpaper(s);
        }},
        {"system:audio-mute-toggle", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            trigger_media_osd(s, "mute");
        }},
        {"dnd:toggle", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            toggle_dnd_mode(s);
        }},
        {"system:idle-lock:on", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            set_idle_lock_enabled(s, true);
        }},
        {"system:idle-lock:off", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            set_idle_lock_enabled(s, false);
        }},
        {"system:lock", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            spawn_argv_detached({has_executable("spinel-lock") ? "spinel-lock" : "swaylock"});
        }},
        {"system:suspend", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            spawn_argv_detached({"sh", "-c", "(spinel-lock || true); systemctl suspend"});
        }},
        {"settings:audio-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_audio_power_state(s);
        }},
        {"settings:mic-mute", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            toggle_mic_mute(s);
        }},
        {"settings:default-apps-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_default_apps(s);
        }},
        {"settings:default-apps-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_default_app(s, r.param("type"), r.param("app"));
        }},
        {"settings:shortcuts-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_shortcuts_config(s);
        }},
        {"settings:shortcuts-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            update_shortcuts_config(s, r.legacy_raw);
        }},
        {"settings:shortcuts-reset", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            reset_shortcuts_config(s);
        }},
        {"theme:refresh", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_theme_state(s);
            native_shell_sync_theme(s);
        }},
        {"theme:export", +[](AppState *, const IpcRequest &, const IpcHostActions &) {
            export_custom_theme_template();
        }},
        {"dock:config-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_dock_config(s);
        }},
        {"settings:snapshots-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_snapshots_state(s);
        }},
        {"settings:snapshot-create", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            create_system_snapshot(s, r.legacy_raw);
        }},
        {"settings:snapshot-rollback", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            rollback_system_snapshot(s, r.legacy_raw);
        }},
        {"settings:snapshot-delete", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            delete_system_snapshot(s, r.legacy_raw);
        }},
        {"settings:locale-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_locale_time_state(s);
        }},
        {"settings:locale-set-tz", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_system_timezone(s, r.legacy_raw);
        }},
        {"settings:locale-set-ntp", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_system_ntp(s, r.legacy_raw);
        }},
        {"settings:locale-set-ntp-servers", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_system_ntp_servers(s, r.legacy_raw);
        }},
        {"settings:locale-sync-ntp", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            sync_system_ntp_now(s, r.legacy_raw);
        }},
        {"settings:locale-set-time", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_system_datetime(s, r.legacy_raw);
        }},
        {"settings:locale-set-rtc", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_system_local_rtc(s, r.legacy_raw);
        }},
        {"settings:locale-set-lang", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_system_locale(s, r.legacy_raw);
        }},
        {"settings:locale-set-clock", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_clock_format(s, r.legacy_raw);
        }},
        {"system:audio-down", +[](AppState *, const IpcRequest &, const IpcHostActions &) {
            spawn_argv_detached({"wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "5%-"});
        }},
        {"system:audio-up", +[](AppState *, const IpcRequest &, const IpcHostActions &) {
            spawn_argv_detached({"wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "5%+"});
        }},
        {"settings:dual-boot", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.open_dual_boot && !is_live_iso_env()) a.open_dual_boot(s);
        }},
        {"power:windows", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.confirm_windows) a.confirm_windows(s);
        }},
        {"power:reboot", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.confirm_power) a.confirm_power(s, false);
        }},
        {"power:shutdown", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.confirm_power) a.confirm_power(s, true);
        }},
        {"telemetry:refresh", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.push_all_telemetry) a.push_all_telemetry(s);
            native_shell_sync_desktop(s);
            native_shell_sync_telemetry(s);
            push_theme_state(s);
            push_perf_config(s);
            push_steam_library(s);
            push_desktop_apps(s);
            push_wallpaper_pref(s);
            push_storage_caches(s);
            push_welcome_status(s);
            if (a.push_windows) a.push_windows(s);
        }},
        {"perf:get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_perf_config(s);
        }},
        {"perf:toggle-gamemode", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            PerfConfig cfg = load_perf_config();
            update_perf_config(s, std::string("gamemode=") + (cfg.gamemode ? "false" : "true"));
            if (a.notify_webui_sync) a.notify_webui_sync("sync-perf");
        }},
        {"perf:toggle-fsr", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            PerfConfig cfg = load_perf_config();
            update_perf_config(s, std::string("fsr=") + (cfg.fsr ? "false" : "true"));
            if (a.notify_webui_sync) a.notify_webui_sync("sync-perf");
        }},
        {"perf:cycle-mangohud", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            PerfConfig cfg = load_perf_config();
            std::string next = cfg.mangohud == "off" ? "compact" : (cfg.mangohud == "compact" ? "full" : "off");
            update_perf_config(s, "mangohud=" + next);
            if (a.notify_webui_sync) a.notify_webui_sync("sync-perf");
        }},
        {"perf:set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            update_perf_config(s, r.legacy_raw);
        }},
        {"perf:apply-steam", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            PerfConfig cfg = load_perf_config();
            SteamPerfApplyResult sr = apply_perf_to_steam_configs(cfg);
            std::string msg;
            bool ok = true;
            if (sr.steam_running) {
                ok = false;
                msg = "检测到 Steam 正在运行中（退出时 Steam 会覆盖本地配置）。请先完全退出 Steam 后再点击「写入全部 Steam 游戏」。";
            } else if (sr.games_updated > 0) {
                msg = "已成功将当前性能参数直接写入 " + std::to_string(sr.games_updated) + " 款已安装 Steam 游戏的启动配置！";
            } else {
                msg = "当前尚未检测到本地已安装的 Steam 游戏；系统全局预设与 MangoHud.conf 已准备就绪。";
            }
            if (s && s->settings_view) {
                eval_js(s->settings_view,
                        "window.__spinelPerfFeedback && window.__spinelPerfFeedback(" +
                            std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
            }
        }},
        {"settings:wifi-list", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_wifi_state(s, false);
            push_proxy_config(s);
        }},
        {"settings:proxy-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_proxy_config(s);
        }},
        {"settings:proxy-save", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            update_proxy_config(s, r.legacy_raw);
        }},
        {"settings:proxy-clear", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            update_proxy_config(s, "enabled=false");
        }},
        {"settings:wifi-scan", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_wifi_state(s, true);
        }},
        {"settings:wifi-connect", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            connect_wifi(s, r.legacy_raw);
        }},
        {"settings:net-ip-apply", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            apply_iface_ip_config(s, r.legacy_raw);
        }},
        {"settings:bt-status", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_bt_state(s, false);
        }},
        {"settings:bt-scan", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_bt_state(s, true);
        }},
        {"settings:bt-power:on", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            set_bt_power(s, true);
        }},
        {"settings:bt-power:off", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            set_bt_power(s, false);
        }},
        {"settings:display-scan", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_display_state(s);
        }},
        {"settings:display-apply", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            apply_display_mode(s, r.legacy_raw);
        }},
        {"settings:doctor-scan", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_doctor_report(s);
        }},
        {"settings:doctor-export", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            export_diagnostic_report(s);
        }},
        {"ime:status", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_ime_state(s);
        }},
        {"ime:preferences-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_ime_preferences(s, r.legacy_raw);
        }},
        {"ime:voice-key-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string error;
            const bool ok = r.params.size() == 1 && r.params.count("api_key") &&
                spinel::ime::set_native_voice_key(r.param("api_key"), error);
            if (s && s->settings_view) eval_js(s->settings_view, std::string("window.__spinelImeFeedback?.(") +
                (ok ? "true,\"语音凭证已更新。\");" : "false,\"无法保存语音凭证，请检查输入服务与 Key 格式。\");"));
            push_ime_state(s);
        }},
        {"ime:mode:en", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            set_ime_active_mode(s, false);
        }},
        {"ime:mode:zh", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            set_ime_active_mode(s, true);
        }},
        {"ime:restart", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            restart_input_daemon(s);
        }},
        {"ime:dict-status", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_ime_dict_state(s);
        }},
        {"ime:dict-pick-import", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.pick_ime_dict) a.pick_ime_dict(s);
        }},
        {"ime:dict-pack-toggle", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string error;
            const bool enabled = (r.param("enabled") == "true" || r.param("enabled") == "1");
            const bool ok = toggle_ime_dict_pack(r.param("id"), enabled, error);
            if (s && s->settings_view) {
                eval_js(s->settings_view, std::string("window.__spinelImeFeedback?.(") +
                    (ok ? "true,\"词库状态已更新并热加载生效。\");" : ("false,\"" + json_escape(error) + "\");")));
            }
            push_ime_dict_state(s);
        }},
        {"ime:dict-pack-remove", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string error;
            const bool ok = remove_ime_dict_pack(r.param("id"), error);
            if (s && s->settings_view) {
                eval_js(s->settings_view, std::string("window.__spinelImeFeedback?.(") +
                    (ok ? "true,\"已移除扩展词库并重载。\");" : ("false,\"" + json_escape(error) + "\");")));
            }
            push_ime_dict_state(s);
        }},
        {"ime:dict-phrase-add", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::uint32_t freq = 50000;
            try {
                const std::string f = r.param("freq");
                if (!f.empty()) {
                    unsigned long parsed = std::stoul(f);
                    if (parsed > 0) freq = static_cast<std::uint32_t>(std::min<unsigned long>(parsed, 100000000UL));
                }
            } catch (...) { freq = 50000; }
            std::string error;
            const bool ok = upsert_ime_custom_phrase(r.param("word"), r.param("pinyin"), freq, error);
            if (s && s->settings_view) {
                eval_js(s->settings_view, std::string("window.__spinelImeFeedback?.(") +
                    (ok ? "true,\"自定义短语已保存并热加载生效。\");" : ("false,\"" + json_escape(error) + "\");")));
            }
            push_ime_dict_state(s);
        }},
        {"ime:dict-phrase-remove", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string error;
            const bool ok = remove_ime_custom_phrase(r.param("word"), r.param("pinyin"), error);
            if (s && s->settings_view) {
                eval_js(s->settings_view, std::string("window.__spinelImeFeedback?.(") +
                    (ok ? "true,\"已删除自定义短语并重载。\");" : ("false,\"" + json_escape(error) + "\");")));
            }
            push_ime_dict_state(s);
        }},
        {"ime:dict-personal-clear", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            std::string error;
            const bool ok = clear_ime_personal_learning(error);
            if (s && s->settings_view) {
                eval_js(s->settings_view, std::string("window.__spinelImeFeedback?.(") +
                    (ok ? "true,\"已清空个人学习词频记录。\");" : ("false,\"" + json_escape(error) + "\");")));
            }
            push_ime_dict_state(s);
        }},
        {"settings:background-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_background_settings(s);
        }},
        {"settings:background-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            change_background_setting(s, r.param("kind"), r.param("scope"), r.param("id"), r.param("action"));
        }},
        {"settings:perms-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            push_perms_state(s);
            push_ai_os_state(s);
            if (a.ai_engine_action) a.ai_engine_action(s, "get", "");
        }},
        {"settings:login-mode-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_login_mode(s, r.legacy_raw);
        }},
        {"settings:ssh-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_ssh_service(s, r.legacy_raw);
        }},
        {"ai:state-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            push_ai_os_state(s);
            if (a.ai_engine_action) a.ai_engine_action(s, "get", "");
        }},
        {"ai:engine-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            if (a.ai_engine_action) a.ai_engine_action(s, "get", "");
        }},
        {"ai:engine-save", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            std::string body = r.legacy_raw;
            auto nl = body.find('\n');
            std::string kv = (nl != std::string::npos) ? body.substr(nl + 1) : body;
            if (a.ai_engine_action) a.ai_engine_action(s, "save", kv);
        }},
        {"ai:engine-test", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            std::string body = r.legacy_raw;
            auto nl = body.find('\n');
            std::string kv = (nl != std::string::npos) ? body.substr(nl + 1) : body;
            if (a.ai_engine_action) a.ai_engine_action(s, "test", kv);
        }},
        {"surface:submit", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            std::string body = r.legacy_raw;
            auto nl = body.find('\n');
            std::string payload = (nl != std::string::npos) ? body.substr(nl + 1) : body;
            if (a.surface_submit) a.surface_submit(s, payload);
        }},
        {"batch:undo", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.batch_undo) a.batch_undo(s, r.param("id"));
        }},
        {"ai:perms-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string body = r.legacy_raw;
            auto nl = body.find('\n');
            std::string kv = (nl != std::string::npos) ? body.substr(nl + 1) : body;
            spinel::ai::AgentPermConfig updated;
            bool ok = spinel::ai::update_agent_perms_kv(kv, updated);
            if (s && s->settings_view) {
                std::string msg = ok ? "AI Agent 能力权限配置已保存（即时生效）" : "写入 agent_perms.conf 失败";
                eval_js(s->settings_view,
                        "window.__spinelAiFeedback && window.__spinelAiFeedback(" +
                            std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
            }
            push_ai_os_state(s);
        }},
        {"settings:perms-polkit", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            restart_polkit_agent(s);
        }},
        {"settings:perms-portal", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            reload_desktop_portals(s);
        }},
        {"perms:set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            apply_flatpak_perm(s, r.legacy_raw);
        }},
        {"perms:portal-reset", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            reset_portal_perm(s, r.legacy_raw);
        }},
        {"sandbox:state-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_sandbox_state(s);
        }},
        {"sandbox:config-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_sandbox_config(s, r.legacy_raw);
        }},
        {"sandbox:add-dir", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            add_sandbox_dir(s, r.legacy_raw);
        }},
        {"sandbox:remove-dir", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            remove_sandbox_dir(s, r.legacy_raw);
        }},
        {"sandbox:start", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            sandbox_session_action(s, "start");
        }},
        {"sandbox:stop", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            sandbox_session_action(s, "stop");
        }},
        {"sandbox:reset", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            sandbox_session_action(s, "reset");
        }},
        {"sandbox:toggle-pip", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            sandbox_session_action(s, "toggle-pip");
        }},
        {"sandbox:diff", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            std::string sid, err;
            if (spinel::ai::present_sandbox_merge_surface(false, &sid, &err) && !sid.empty() && a.open_surface) {
                a.open_surface(s, sid);
            }
        }},
        {"sandbox:diff:async", +[](AppState *, const IpcRequest &, const IpcHostActions &) {
            std::string sid, err;
            (void)spinel::ai::present_sandbox_merge_surface(true, &sid, &err);
        }},
        {"sandbox:app-add", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            add_sandbox_app_ipc(s, r.legacy_raw);
        }},
        {"sandbox:app-remove", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            remove_sandbox_app_ipc(s, r.legacy_raw);
        }},
        {"sandbox:app-autostart", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_sandbox_app_autostart_ipc(s, r.legacy_raw);
        }},
        {"sandbox:app-launch", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            launch_sandbox_app_ipc(s, r.legacy_raw);
        }},
        {"relay:state-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_relay_state(s, true);
        }},
        {"relay:login", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            relay_auth_ipc(s, r.legacy_raw, false);
        }},
        {"relay:register", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            relay_auth_ipc(s, r.legacy_raw, true);
        }},
        {"relay:pair-create", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            relay_pair_create_ipc(s);
        }},
        {"relay:pair-claim", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            relay_pair_claim_ipc(s, r.legacy_raw);
        }},
        {"relay:set-allow-remote", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            relay_set_allow_remote_ipc(s, r.legacy_raw);
        }},
        {"relay:set-allow-host-remote", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            relay_set_allow_host_remote_ipc(s, r.legacy_raw);
        }},
        {"relay:set-device-name", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            relay_set_device_name_ipc(s, r.legacy_raw);
        }},
        {"relay:device-remove", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            relay_device_remove_ipc(s, r.legacy_raw);
        }},
        {"relay:reset-fp", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            relay_reset_fp_ipc(s);
        }},
        {"relay:logout", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            relay_logout_ipc(s);
        }},
        {"settings:procs-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_process_list(s);
        }},
        {"monitor:procs-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_process_list(s);
        }},
        {"monitor:memory-clean", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            cleanup_monitor_memory(s, r.legacy_raw);
        }},
        {"monitor:temp-clean", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            cleanup_monitor_memory(s, r.legacy_raw);
        }},
        {"settings:devices-get", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            push_devices_state(s);
        }},
        {"doctor:open", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_doctor) a.open_doctor(s);
        }},
        {"monitor:open", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            std::string tab = r.param("tab", r.param("id", "procs"));
            if (a.open_monitor) a.open_monitor(s, tab == "logs" ? "logs" : "procs");
        }},
        {"drop:open", +[](AppState *s, const IpcRequest &, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_drop) a.open_drop(s, "");
        }},
        {"drop:share", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_drop) a.open_drop(s, r.legacy_raw);
        }},
        {"drop:state", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "state", r.legacy_raw);
        }},
        {"drop:toggle", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "toggle", r.legacy_raw);
        }},
        {"drop:regen-token", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "regen-token", r.legacy_raw);
        }},
        {"drop:pick-files", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "pick-files", r.legacy_raw);
        }},
        {"drop:pick-dir", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "pick-dir", r.legacy_raw);
        }},
        {"drop:open-dir", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "open-dir", r.legacy_raw);
        }},
        {"drop:clear-shared", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "clear-shared", r.legacy_raw);
        }},
        {"drop:send-text", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            std::string txt = r.param("text");
            if (a.drop_action) a.drop_action(s, "send-text", txt.empty() ? r.legacy_raw : txt);
        }},
        {"drop:send-clipboard", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "send-clipboard", r.legacy_raw);
        }},
        {"devices:audio-disable", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            disable_audio_device(s, r.legacy_raw);
        }},
        {"clip:clear", +[](AppState *, const IpcRequest &, const IpcHostActions &) {
            clear_clipboard_history();
        }},
        {"clip:toggle", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            native_shell_toggle_clipboard(s);
        }},
        {"system:night-light:toggle", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            toggle_night_light(s);
        }},
        {"media:play-pause", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            send_mpris_command("play-pause");
            native_shell_sync_media_player(s);
        }},
        {"media:next", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            send_mpris_command("next");
            native_shell_sync_media_player(s);
        }},
        {"media:prev", +[](AppState *s, const IpcRequest &, const IpcHostActions &) {
            send_mpris_command("prev");
            native_shell_sync_media_player(s);
        }},
        {"workspace:next", +[](AppState *, const IpcRequest &, const IpcHostActions &a) {
            if (a.workspace_step) a.workspace_step(1);
        }},
        {"workspace:prev", +[](AppState *, const IpcRequest &, const IpcHostActions &a) {
            if (a.workspace_step) a.workspace_step(-1);
        }},
    };

    // Prefix / parameterized routes (support both "prefix:val" and JSON params)
    static const PrefixRoute kPrefixRoutes[] = {
        {"steam:launch:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string appid = arg_or_param(r, "steam:launch:", {"appid", "id"});
            if (appid.empty()) return;
            native_shell_set_cc_visible(s, false);
            ensure_steam_play_preconfig();
            launch_steam_game(appid, load_perf_config());
        }},
        {"steam:compat:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            open_steam_compatdata(s, arg_or_param(r, "steam:compat:", {"appid", "id"}));
        }},
        {"steam:override-clear:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            handle_game_override_command(s, arg_or_param(r, "steam:override-clear:", {"appid", "id"}), true);
        }},
        {"app:launch:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            launch_desktop_app_id(arg_or_param(r, "app:launch:", {"id", "app"}));
        }},
        {"sandbox:launch:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            std::string target_cmd = arg_or_param(r, "sandbox:launch:", {"cmd", "id"});
            launch_async_task("", [s, target_cmd]() {
                std::string err;
                if (launch_cmd_in_sandbox(target_cmd, err)) {
                    g_idle_add(+[](gpointer d) -> gboolean {
                        auto *st = static_cast<AppState *>(d);
                        if (st && !st->shutting_down.load()) native_shell_sync_sandbox(st, "show");
                        return G_SOURCE_REMOVE;
                    }, s);
                } else {
                    append_app_log("[Sandbox] launch failed (" + target_cmd + "): " + err);
                    notify_app_launch_failure("平行沙箱中的应用", err);
                }
            });
        }},
        {"store:open:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_store) a.open_store(s, arg_or_param(r, "store:open:", {"focus", "id"}));
        }},
        {"store:launch:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.store_launch) a.store_launch(s, arg_or_param(r, "store:launch:", {"id"}));
        }},
        {"settings:open:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            std::string tab = arg_or_param(r, "settings:open:", {"tab", "id"});
            if (tab == "procs" || tab == "logs") {
                native_shell_set_cc_visible(s, false);
                if (a.open_monitor) a.open_monitor(s, tab);
                return;
            }
            if (tab == "system" || tab == "locale" || tab == "wifi" || tab == "bt" || tab == "display" || tab == "devices" || tab == "audio" || tab == "shortcuts" ||
                tab == "perf" || tab == "default-apps" || tab == "background" || tab == "appearance" || tab == "perms" || tab == "snapshots" || tab == "updates" || tab == "relay") {
                native_shell_set_cc_visible(s, false);
                if (a.open_settings) a.open_settings(s, tab);
            }
        }},
        {"relay:connect:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string did = arg_or_param(r, "relay:connect:", {"device_id", "id"});
            std::string mode = r.param("mode", "sandbox");
            if (!did.empty()) relay_connect_remote_ipc(s, did, mode == "host");
        }},
        {"relay:connect-host:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string did = arg_or_param(r, "relay:connect-host:", {"device_id", "id"});
            if (!did.empty()) relay_connect_remote_ipc(s, did, true);
        }},
        {"monitor:open:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            std::string tab = arg_or_param(r, "monitor:open:", {"tab", "id"});
            native_shell_set_cc_visible(s, false);
            if (a.open_monitor) {
                if (tab == "logs:mcp") a.open_monitor(s, "logs:mcp");
                else a.open_monitor(s, tab == "logs" ? "logs" : "procs");
            }
        }},
        {"devices:mount:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            mount_block_device(s, arg_or_param(r, "devices:mount:", {"dev", "path"}), false);
        }},
        {"devices:mount-ro:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            mount_block_device(s, arg_or_param(r, "devices:mount-ro:", {"dev", "path"}), true);
        }},
        {"devices:unmount:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            unmount_block_device(s, arg_or_param(r, "devices:unmount:", {"dev", "path"}));
        }},
        {"devices:eject:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            eject_block_device(s, arg_or_param(r, "devices:eject:", {"disk", "dev", "path"}));
        }},
        {"devices:open:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            open_mount_folder(s, arg_or_param(r, "devices:open:", {"path"}));
        }},
        {"devices:fstab-set", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_block_fstab_mount(s, r.legacy_raw);
        }},
        {"devices:fstab-remove", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            remove_block_fstab_mount(s, r.legacy_raw);
        }},
        {"devices:audio-enable:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            enable_audio_device(s, arg_or_param(r, "devices:audio-enable:", {"node", "name"}));
        }},
        {"system:audio-set:", +[](AppState *, const IpcRequest &r, const IpcHostActions &) {
            std::string v = arg_or_param(r, "system:audio-set:", {"value", "pct"});
            int pct = std::clamp(std::atoi(v.c_str()), 0, 100);
            spawn_argv_detached({"wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", std::to_string(pct) + "%"});
        }},
        {"system:brightness-set:", +[](AppState *, const IpcRequest &r, const IpcHostActions &) {
            std::string v = arg_or_param(r, "system:brightness-set:", {"value", "pct"});
            int pct = std::clamp(std::atoi(v.c_str()), 5, 100);
            set_system_brightness_pct(pct);
        }},
        {"system:screenshot:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string smode = arg_or_param(r, "system:screenshot:", {"mode"}) == "full" ? "full" : "area";
            native_shell_set_cc_visible(s, false);
            auto *shot_arg = new std::string(smode);
            g_timeout_add(180, [](gpointer d) -> gboolean {
                std::unique_ptr<std::string> m(static_cast<std::string *>(d));
                if (has_executable("spinel-screenshot")) {
                    spawn_argv_detached({"spinel-screenshot", *m});
                } else if (has_executable("grim")) {
                    spawn_argv_detached({"grim"});
                }
                return G_SOURCE_REMOVE;
            }, shot_arg);
        }},
        {"system:record:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string mode = arg_or_param(r, "system:record:", {"mode"});
            native_shell_set_cc_visible(s, false);
            auto *rec_mode = new std::string(mode);
            g_timeout_add(180, [](gpointer d) -> gboolean {
                std::unique_ptr<std::string> m(static_cast<std::string *>(d));
                if (has_executable("spinel-record")) {
                    if (*m == "stop") {
                        spawn_argv_detached({"spinel-record", "stop"});
                    } else if (*m == "gif") {
                        spawn_argv_detached({"spinel-record", "toggle", "area", "--gif"});
                    } else if (*m == "full") {
                        spawn_argv_detached({"spinel-record", "toggle", "full"});
                    } else {
                        spawn_argv_detached({"spinel-record", "toggle", "area"});
                    }
                }
                return G_SOURCE_REMOVE;
            }, rec_mode);
        }},
        {"system:power-profile:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_power_profile(s, arg_or_param(r, "system:power-profile:", {"profile", "value"}));
        }},
        {"settings:audio-sink:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_audio_default_node(s, std::atoi(arg_or_param(r, "settings:audio-sink:", {"id"}).c_str()), true);
        }},
        {"settings:audio-source:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_audio_default_node(s, std::atoi(arg_or_param(r, "settings:audio-source:", {"id"}).c_str()), false);
        }},
        {"settings:mic-vol:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            set_mic_volume(s, std::atoi(arg_or_param(r, "settings:mic-vol:", {"value", "pct"}).c_str()));
        }},
        {"settings:audio-test-speaker:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            test_audio_speaker(s, arg_or_param(r, "settings:audio-test-speaker:", {"channel", "value"}));
        }},
        {"settings:audio-test-mic:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            toggle_mic_test(s, arg_or_param(r, "settings:audio-test-mic:", {"mode", "action"}));
        }},
        {"window:toggle:", +[](AppState *, const IpcRequest &r, const IpcHostActions &a) {
            uint64_t wid = std::strtoull(arg_or_param(r, "window:toggle:", {"id", "wid"}).c_str(), nullptr, 10);
            if (wid > 0 && a.window_toggle) a.window_toggle(wid);
        }},
        {"window:maximize:", +[](AppState *, const IpcRequest &r, const IpcHostActions &a) {
            uint64_t wid = std::strtoull(arg_or_param(r, "window:maximize:", {"id", "wid"}).c_str(), nullptr, 10);
            if (wid > 0 && a.window_maximize) a.window_maximize(wid);
        }},
        {"window:minimize:", +[](AppState *, const IpcRequest &r, const IpcHostActions &a) {
            uint64_t wid = std::strtoull(arg_or_param(r, "window:minimize:", {"id", "wid"}).c_str(), nullptr, 10);
            if (wid > 0 && a.window_minimize) a.window_minimize(wid);
        }},
        {"window:close:", +[](AppState *, const IpcRequest &r, const IpcHostActions &a) {
            uint64_t wid = std::strtoull(arg_or_param(r, "window:close:", {"id", "wid"}).c_str(), nullptr, 10);
            if (wid > 0 && a.window_close) a.window_close(wid);
        }},
        {"window:quit:", +[](AppState *, const IpcRequest &r, const IpcHostActions &a) {
            uint64_t wid = std::strtoull(arg_or_param(r, "window:quit:", {"id", "wid"}).c_str(), nullptr, 10);
            if (wid > 0 && a.window_quit) a.window_quit(wid);
        }},
        {"wallpaper:builtin:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (set_builtin_wallpaper(s, arg_or_param(r, "wallpaper:builtin:", {"id"}))) {
                if (a.notify_webui_sync) a.notify_webui_sync("sync-theme");
            }
        }},
        {"wallpaper:set:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            std::string wp = arg_or_param(r, "wallpaper:set:", {"id", "theme"});
            if (wp == "crystal-blue") wp = "crystal-aurora";
            else if (wp == "obsidian-purple") wp = "obsidian-neon";
            else if (wp == "emerald-aurora") wp = "emerald-nordic";
            set_active_theme(s, wp);
            if (a.notify_webui_sync) a.notify_webui_sync("sync-theme");
        }},
        {"theme:set:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            set_active_theme(s, arg_or_param(r, "theme:set:", {"id", "theme"}));
            if (a.notify_webui_sync) a.notify_webui_sync("sync-theme");
        }},
        {"dock:config-set:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            set_dock_mode(s, arg_or_param(r, "dock:config-set:", {"mode", "value"}));
            if (a.notify_webui_sync) a.notify_webui_sync("sync-dock");
        }},
        {"settings:wifi-disconnect:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            disconnect_iface(s, arg_or_param(r, "settings:wifi-disconnect:", {"device", "iface"}));
        }},
        {"settings:bt-connect:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            bt_device_action(s, "connect", arg_or_param(r, "settings:bt-connect:", {"mac", "id"}));
        }},
        {"settings:bt-disconnect:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            bt_device_action(s, "disconnect", arg_or_param(r, "settings:bt-disconnect:", {"mac", "id"}));
        }},
        {"settings:bt-remove:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            bt_device_action(s, "remove", arg_or_param(r, "settings:bt-remove:", {"mac", "id"}));
        }},
        {"settings:logs:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            push_system_logs(s, arg_or_param(r, "settings:logs:", {"source"}));
        }},
        {"monitor:logs:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            push_system_logs(s, arg_or_param(r, "monitor:logs:", {"source"}));
        }},
        {"settings:logs-clear:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            clear_system_logs(s, arg_or_param(r, "settings:logs-clear:", {"source"}));
        }},
        {"monitor:logs-clear:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            clear_system_logs(s, arg_or_param(r, "monitor:logs-clear:", {"source"}));
        }},
        {"surface:open:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.open_surface) a.open_surface(s, arg_or_param(r, "surface:open:", {"id"}));
        }},
        {"surface:get:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.surface_get) a.surface_get(s, arg_or_param(r, "surface:get:", {"id"}));
        }},
        {"batch:undo:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.batch_undo) a.batch_undo(s, arg_or_param(r, "batch:undo:", {"id"}));
        }},
        {"perms:reset:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            reset_flatpak_app_perms(s, arg_or_param(r, "perms:reset:", {"app", "id"}));
        }},
        {"ai:copy-snippet:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string target = arg_or_param(r, "ai:copy-snippet:", {"target"});
            std::string snip = spinel::ai::build_mcp_client_snippet(target);
            copy_text_to_clipboard(snip);
            if (s && s->settings_view) {
                eval_js(s->settings_view,
                        "window.__spinelAiFeedback && window.__spinelAiFeedback(true,\"已复制 spinel-os-mcp 配置片段到剪贴板\");");
            }
        }},
        {"ai:install-mcp:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string target = arg_or_param(r, "ai:install-mcp:", {"target"});
            std::string out_path, err;
            bool ok = spinel::ai::install_mcp_client_config(target, out_path, err);
            if (s && s->settings_view) {
                std::string msg = ok
                    ? ("已安全合并写入 " + out_path + "（若客户端已打开，请重载 MCP 或重启会话使其生效）")
                    : err;
                eval_js(s->settings_view,
                        "window.__spinelAiFeedback && window.__spinelAiFeedback(" +
                            std::string(ok ? "true" : "false") + ",\"" + json_escape(msg) + "\");");
            }
            push_ai_os_state(s);
        }},
        {"procs:kill:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            kill_process_by_pid(s, std::atoi(arg_or_param(r, "procs:kill:", {"pid"}).c_str()), false);
        }},
        {"procs:force:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            kill_process_by_pid(s, std::atoi(arg_or_param(r, "procs:force:", {"pid"}).c_str()), true);
        }},
        {"clip:copy:", +[](AppState *, const IpcRequest &r, const IpcHostActions &) {
            size_t idx = static_cast<size_t>(std::strtoul(arg_or_param(r, "clip:copy:", {"index", "idx"}).c_str(), nullptr, 10));
            auto items = load_clipboard_history();
            if (idx < items.size()) {
                if (items[idx].kind == "image" && !items[idx].image_path.empty()) {
                    copy_image_file_to_clipboard(items[idx].image_path);
                } else {
                    copy_text_to_clipboard(items[idx].text);
                }
            }
        }},
        {"clip:copy-id:", +[](AppState *, const IpcRequest &r, const IpcHostActions &) {
            std::string cid = arg_or_param(r, "clip:copy-id:", {"id"});
            if (!cid.empty()) copy_clipboard_item_by_id(cid);
        }},
        {"system:night-light:temp:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            std::string v = arg_or_param(r, "system:night-light:temp:", {"temp", "value"});
            int k = std::atoi(v.c_str());
            if (k > 0) set_night_light_temp(s, k);
        }},
        {"launcher:copy:", +[](AppState *, const IpcRequest &r, const IpcHostActions &) {
            std::string val = arg_or_param(r, "launcher:copy:", {"value", "text"});
            if (!val.empty()) copy_text_to_clipboard(val);
        }},
        {"launcher:open-file:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            std::string path = arg_or_param(r, "launcher:open-file:", {"path"});
            if (!path.empty()) open_path_default(path, "Launcher:File");
        }},
        {"launcher:reveal-file:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &) {
            native_shell_set_cc_visible(s, false);
            std::string path = arg_or_param(r, "launcher:reveal-file:", {"path"});
            if (path.empty()) return;
            std::error_code ec;
            fs::path p(path);
            fs::path dir = fs::is_directory(p, ec) ? p : p.parent_path();
            if (has_executable("spinel-files")) {
                spawn_argv_logged({"spinel-files", dir.string()}, "Files:Reveal");
            } else {
                open_path_default(dir.string(), "Files:Reveal");
            }
        }},
        {"workspace:switch:", +[](AppState *, const IpcRequest &r, const IpcHostActions &a) {
            int idx1 = std::atoi(arg_or_param(r, "workspace:switch:", {"index", "num"}).c_str());
            if (idx1 >= 1 && a.workspace_switch) {
                a.workspace_switch(idx1);
            }
        }},
        {"drop:share:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            native_shell_set_cc_visible(s, false);
            if (a.open_drop) a.open_drop(s, arg_or_param(r, "drop:share:", {"path"}));
        }},
        {"drop:select-ip:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "select-ip", arg_or_param(r, "drop:select-ip:", {"ip"}));
        }},
        {"drop:remove-shared:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "remove-shared", arg_or_param(r, "drop:remove-shared:", {"id"}));
        }},
        {"drop:open-received:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "open-received", arg_or_param(r, "drop:open-received:", {"id"}));
        }},
        {"drop:copy-text:", +[](AppState *s, const IpcRequest &r, const IpcHostActions &a) {
            if (a.drop_action) a.drop_action(s, "copy-text", arg_or_param(r, "drop:copy-text:", {"id"}));
        }},
    };

    bool handled = false;
    if (auto it = kExactRoutes.find(req.method); it != kExactRoutes.end()) {
        it->second(state, req, actions);
        handled = true;
    } else {
        for (const auto &pr : kPrefixRoutes) {
            if (req.method.rfind(pr.prefix, 0) == 0 ||
                (req.is_json && (req.method + ":") == pr.prefix)) {
                pr.fn(state, req, actions);
                handled = true;
                break;
            }
        }
    }

    if (req.has_id) {
        std::ostringstream rep;
        rep << "{\"id\":" << req.id_json
            << ",\"ok\":" << (handled ? "true" : "false")
            << ",\"method\":\"" << json_escape(req.method) << "\"";
        if (!handled) {
            rep << ",\"error\":\"unknown_method\"";
        }
        rep << "}";
        std::string reply = rep.str();
        if (reply_json_out) {
            *reply_json_out = reply;
        } else {
            post_ipc_reply_to_views(state, reply);
        }
    }
    return handled;
}
