#include "background_services.hpp"
#include "common.hpp"
#include <gio/gdesktopappinfo.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unistd.h>
#include <sys/stat.h>

namespace spinel::background {
namespace {
namespace fs = std::filesystem;
fs::path user_config() {
    const char *path = std::getenv("XDG_CONFIG_HOME");
    return path && fs::path(path).is_absolute() ? fs::path(path) : fs::path(home_dir()) / ".config";
}
constexpr auto manager = "/org/freedesktop/systemd1";
constexpr auto manager_interface = "org.freedesktop.systemd1.Manager";
constexpr auto unit_interface = "org.freedesktop.systemd1.Unit";
struct Known { const char *scope, *id, *name, *purpose; std::vector<std::string> triggers; };
const std::vector<Known> optional_services{
    {"system", "docker.service", "Docker 容器引擎", "运行容器与部分平行沙箱；停止可能影响容器中的应用。", {"docker.socket"}},
    {"system", "containerd.service", "容器运行服务", "为 Docker 等容器工具提供运行支持。", {}},
    {"system", "cups.service", "打印服务", "支持本地、网络及虚拟打印机。", {"cups.socket", "cups.path"}},
    {"system", "cups-browsed.service", "网络打印机发现", "自动发现并添加网络中的打印机。", {}},
    {"system", "ollama.service", "Ollama 模型服务", "在本机提供大模型推理接口。", {}},
    {"user", "ollama.service", "Ollama 用户服务", "为当前账号提供本地模型接口。", {}},
    {"user", "spinel-vllm.service", "vLLM 模型服务", "为当前账号提供模型推理服务。", {}}
};
const Known *known(const std::string &scope, const std::string &id) {
    for (const auto &item : optional_services) if (scope == item.scope && id == item.id) return &item;
    return nullptr;
}
bool valid_id(const std::string &id, const std::string &suffix) {
    return id.size() > suffix.size() && id.size() < 240 && id.ends_with(suffix) && id[0] != '.' &&
        id.find('/') == std::string::npos && id.find("..") == std::string::npos &&
        std::all_of(id.begin(), id.end(), [](unsigned char c) { return c >= 32 && c != 127; });
}
std::string text(GVariant *dictionary, const char *key) {
    const char *value = nullptr;
    return dictionary && g_variant_lookup(dictionary, key, "&s", &value) ? value : "";
}
bool boolean(GVariant *dictionary, const char *key) {
    gboolean value = false; return dictionary && g_variant_lookup(dictionary, key, "b", &value) && value;
}
GVariant *call(GDBusConnection *connection, const char *path, const char *interface, const char *method,
               GVariant *args, GCancellable *cancel, GError **error, bool write = false) {
    return g_dbus_connection_call_sync(connection, "org.freedesktop.systemd1", path, interface, method, args,
        nullptr, write ? G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION : G_DBUS_CALL_FLAGS_NONE,
        write ? 120000 : 1500, cancel, error);
}
GVariant *properties(GDBusConnection *connection, const std::string &path, const char *interface, GCancellable *cancel) {
    g_autoptr(GVariant) result = call(connection, path.c_str(), "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", interface), cancel, nullptr);
    return result ? g_variant_get_child_value(result, 0) : nullptr;
}
std::string file_state(GDBusConnection *connection, const std::string &id, GCancellable *cancel) {
    g_autoptr(GVariant) result = call(connection, manager, manager_interface, "GetUnitFileState", g_variant_new("(s)", id.c_str()), cancel, nullptr);
    if (!result) return {};
    const char *state = nullptr; g_variant_get(result, "(&s)", &state); return state;
}
std::string load_unit(GDBusConnection *connection, const std::string &id, GCancellable *cancel, std::string &error) {
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GVariant) result = call(connection, manager, manager_interface, "LoadUnit", g_variant_new("(s)", id.c_str()), cancel, &failure);
    if (!result) { error = failure ? failure->message : "无法读取服务。"; return {}; }
    const char *path = nullptr; g_variant_get(result, "(&o)", &path); return path;
}
std::string executable(GKeyFile *file) {
    g_autofree char *command = g_key_file_get_string(file, "Desktop Entry", "Exec", nullptr);
    if (!command) return {};
    int count = 0; g_auto(GStrv) argv = nullptr;
    if (!g_shell_parse_argv(command, &count, &argv, nullptr) || !count) return {};
    int i = 0;
    if (fs::path(argv[0]).filename() == "env") {
        i = 1;
        while (i < count && (std::string(argv[i]).find('=') != std::string::npos || std::string(argv[i]) == "--")) ++i;
    }
    if (i >= count || argv[i][0] == '-') return {};
    return fs::path(argv[i]).filename().string();
}
bool protected_desktop(GKeyFile *file, const std::string &id) {
    static const std::set<std::string> core{
        "labwc", "spinel-shell", "spinel-ime", "spinel-ime-session", "start-spinel-desktop", "polkit-gnome-authentication-agent-1",
        "pipewire", "wireplumber", "dbus-daemon", "dbus-broker", "gnome-keyring-daemon", "spice-vdagent", "vmware-user", "vmware-user-suid-wrapper", "xdg-user-dirs-update",
        "at-spi-bus-launcher", "at-spi2-registryd", "fcitx5", "fcitx", "ibus-daemon", "systemctl", "sh", "bash", "zsh", "python", "python3", "pkexec", "sudo", "env"
    };
    const auto program = executable(file);
    return program.empty() || core.contains(program) || id.starts_with("org.spinelos.") ||
        id.find("fcitx") != std::string::npos || id.find("polkit") != std::string::npos || id.find("keyring") != std::string::npos;
}
std::map<std::string, fs::path> desktop_files() {
    std::map<std::string, fs::path> result;
    std::vector<fs::path> directories;
    if (const char *configured = std::getenv("XDG_CONFIG_DIRS"); configured && *configured) {
        std::istringstream stream(configured); std::string path;
        while (std::getline(stream, path, ':')) if (fs::path(path).is_absolute()) directories.emplace_back(path);
    } else directories.emplace_back("/etc/xdg");
    directories.insert(directories.begin(), user_config());
    for (const auto &directory : directories) {
        std::error_code error;
        for (const auto &entry : fs::directory_iterator(directory / "autostart", error)) {
            const auto id = entry.path().filename().string();
            if (!valid_id(id, ".desktop") || result.contains(id)) continue;
            if (entry.is_regular_file(error)) result.emplace(id, entry.path());
        }
    }
    return result;
}
bool applies(GKeyFile *file) {
    const std::string desktop = std::getenv("XDG_CURRENT_DESKTOP") ? std::getenv("XDG_CURRENT_DESKTOP") : "SpinelOS:GNOME";
    std::set<std::string> desktops; std::istringstream stream(desktop); std::string part;
    while (std::getline(stream, part, ':')) desktops.insert(part);
    for (const char *key : {"OnlyShowIn", "NotShowIn"}) {
        gsize size = 0; g_auto(GStrv) names = g_key_file_get_string_list(file, "Desktop Entry", key, &size, nullptr);
        if (!names) continue;
        bool match = false; for (gsize i = 0; i < size; ++i) match |= desktops.contains(names[i]);
        if ((std::string(key) == "OnlyShowIn" && !match) || (std::string(key) == "NotShowIn" && match)) return false;
    }
    g_autofree char *try_exec = g_key_file_get_string(file, "Desktop Entry", "TryExec", nullptr);
    if (try_exec && *try_exec) {
        g_autofree char *found = g_find_program_in_path(try_exec); if (!found) return false;
    }
    return true;
}
void unit_state(GDBusConnection *connection, const std::string &path, Item &item, GCancellable *cancel) {
    g_autoptr(GVariant) props = properties(connection, path, unit_interface, cancel);
    if (!props) {
        item.note = "暂时无法读取服务状态。"; item.state = "unknown"; item.can_run = false;
        if (item.kind != "autostart") item.can_enable = false;
        return;
    }
    const auto identity = text(props, "Id");
    if (identity != (item.kind == "autostart" ? autostart_unit(item.id) : item.id)) {
        item.protected_item = true; item.note = "服务别名由系统管理。"; item.can_run = item.can_enable = false;
    }
    item.state = text(props, "ActiveState");
    item.running = item.state == "active" || item.state == "activating" || item.state == "reloading" || item.state == "deactivating";
    item.can_run = !item.protected_item && boolean(props, item.running ? "CanStop" : "CanStart");
    if (item.kind != "autostart") {
        const auto state = text(props, "UnitFileState");
        if (item.startup_state.empty()) item.startup_state = state;
        item.enabled = item.startup_state == "enabled";
        item.can_enable = !item.protected_item && (item.startup_state == "enabled" || item.startup_state == "disabled");
    }
    if (!item.running) item.memory = 0;
    else {
        g_autoptr(GVariant) service = properties(connection, path, "org.freedesktop.systemd1.Service", cancel);
        guint64 memory = G_MAXUINT64;
        if (service && g_variant_lookup(service, "MemoryCurrent", "t", &memory) && memory != G_MAXUINT64) item.memory = memory;
    }
}
bool verify_identity(GDBusConnection *connection, const std::string &scope, const std::string &id,
                     const std::string &filename, GCancellable *cancel, std::string &error, bool check_dependencies = false) {
    const auto path = load_unit(connection, id, cancel, error); if (path.empty()) return false;
    g_autoptr(GVariant) props = properties(connection, path, unit_interface, cancel);
    if (!props || text(props, "Id") != id) { error = "服务身份不明确，操作已拒绝。"; return false; }
    if (!filename.empty()) {
        const auto files = desktop_files(); const auto found = files.find(filename);
        const auto source = text(props, "SourcePath");
        if (scope != "user" || found == files.end() || fs::path(source).filename() != filename) {
            error = "登录启动项与服务不匹配。"; return false;
        }
        // Both paths must belong to the standard autostart search directories.
        std::error_code ec; const auto canonical = fs::weakly_canonical(source, ec);
        bool trusted = !ec && canonical == fs::weakly_canonical(found->second, ec);
        if (!trusted) {
            const auto dirs = g_get_system_config_dirs();
            for (size_t i = 0; dirs && dirs[i]; ++i)
                if (canonical == fs::path(dirs[i]) / "autostart" / filename) trusted = true;
        }
        if (!trusted) { error = "登录服务来源不匹配。"; return false; }
        g_autoptr(GKeyFile) source_file = g_key_file_new();
        if (!g_key_file_load_from_file(source_file, source.c_str(), G_KEY_FILE_NONE, nullptr) || protected_desktop(source_file, filename)) {
            error = "原有登录服务属于系统组件，操作已拒绝。"; return false;
        }
    }
    if (!check_dependencies) return true;
    std::vector<std::string> pending{id}; std::set<std::string> visited;
    while (!pending.empty()) {
        const auto current = pending.back(); pending.pop_back();
        if (!visited.insert(current).second) continue;
        if (visited.size() > 128) { error = "服务依赖过多，无法安全停止。"; return false; }
        std::string ignored; const auto current_path = load_unit(connection, current, cancel, ignored);
        g_autoptr(GVariant) state = current_path.empty() ? nullptr : properties(connection, current_path, unit_interface, cancel);
        if (!state) { error = "无法确认服务依赖状态，操作已拒绝。"; return false; }
        for (const char *key : {"RequiredBy", "BoundBy", "ConsistsOf", "PropagatesStopTo"}) {
            g_autoptr(GVariant) links = g_variant_lookup_value(state, key, G_VARIANT_TYPE("as"));
            if (!links) continue;
            GVariantIter it; const char *dependency = nullptr; g_variant_iter_init(&it, links);
            while (g_variant_iter_next(&it, "&s", &dependency)) {
                if (visited.contains(dependency)) continue;
                const auto dep_path = load_unit(connection, dependency, cancel, ignored);
                g_autoptr(GVariant) dep = dep_path.empty() ? nullptr : properties(connection, dep_path, unit_interface, cancel);
                const auto active = text(dep, "ActiveState");
                if (dep && active != "active" && active != "activating" && active != "reloading" && active != "deactivating") continue;
                bool optional = manageable_service(scope, dependency);
                for (const auto &service : optional_services)
                    if (scope == service.scope && std::find(service.triggers.begin(), service.triggers.end(), dependency) != service.triggers.end()) optional = true;
                if (!optional || !dep || text(dep, "Id") != dependency) {
                    error = "此服务被系统或其他正在运行的服务依赖，操作已拒绝。"; return false;
                }
                pending.emplace_back(dependency);
            }
        }
    }
    return true;
}
}

bool manageable_service(const std::string &scope, const std::string &unit) { return known(scope, unit) != nullptr; }
std::string autostart_unit(const std::string &filename) {
    if (!valid_id(filename, ".desktop")) return {};
    std::string escaped; const auto stem = filename.substr(0, filename.size() - 8);
    for (size_t i = 0; i < stem.size(); ++i) {
        const unsigned char c = stem[i];
        if ((g_ascii_isalnum(c) || c == '_' || c == '.' || c == ':') && !(i == 0 && c == '.')) escaped += c;
        else { char hex[5]; std::snprintf(hex, sizeof(hex), "\\x%02x", c); escaped += hex; }
    }
    return "app-" + escaped + "@autostart.service";
}
std::vector<Item> autostart_items() {
    std::vector<Item> items;
    for (const auto &[id, path] : desktop_files()) {
        g_autoptr(GKeyFile) file = g_key_file_new();
        if (!g_key_file_load_from_file(file, path.c_str(), static_cast<GKeyFileFlags>(G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS), nullptr)) continue;
        g_autofree char *name = g_key_file_get_locale_string(file, "Desktop Entry", "Name", nullptr, nullptr);
        g_autofree char *purpose = g_key_file_get_locale_string(file, "Desktop Entry", "Comment", nullptr, nullptr);
        Item item; item.kind = "autostart"; item.scope = "user"; item.id = id; item.name = name ? name : id;
        item.purpose = purpose && *purpose ? purpose : "登录桌面时启动此应用。";
        item.enabled = !g_key_file_get_boolean(file, "Desktop Entry", "Hidden", nullptr) &&
            (!g_key_file_has_key(file, "Desktop Entry", "X-GNOME-Autostart-enabled", nullptr) || g_key_file_get_boolean(file, "Desktop Entry", "X-GNOME-Autostart-enabled", nullptr));
        item.protected_item = protected_desktop(file, id); item.can_enable = !item.protected_item && (item.enabled || applies(file));
        item.state = "unknown";
        if (item.protected_item) item.note = "会话或系统组件，由系统管理。";
        else if (!applies(file)) item.note = "当前桌面不适用或程序尚未安装。";
        else item.note = "自动启动的修改只影响下次登录；当前运行状态由服务管理器提供。";
        items.push_back(std::move(item));
    }
    return items;
}
bool set_autostart(const std::string &filename, bool enabled, std::string &error) {
    error.clear();
    if (!valid_id(filename, ".desktop")) { error = "无效的启动项。"; return false; }
    const auto files = desktop_files(); const auto found = files.find(filename);
    if (found == files.end()) { error = "启动项已不存在，请刷新。"; return false; }
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_file(file, found->second.c_str(), static_cast<GKeyFileFlags>(G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS), nullptr) ||
        protected_desktop(file, filename) || (enabled && !applies(file))) { error = "此启动项由系统管理，无法修改。"; return false; }
    const fs::path directory = fs::path(user_config()) / "autostart", destination = directory / filename;
    std::error_code ec;
    if (fs::is_symlink(directory, ec) || fs::is_symlink(destination, ec)) { error = "启动目录或文件由外部链接管理，无法自动修改。"; return false; }
    fs::create_directories(directory, ec);
    if (ec) { error = "无法创建用户启动目录。"; return false; }
    g_key_file_set_boolean(file, "Desktop Entry", "Hidden", !enabled);
    if (g_key_file_has_key(file, "Desktop Entry", "X-GNOME-Autostart-enabled", nullptr))
        g_key_file_set_boolean(file, "Desktop Entry", "X-GNOME-Autostart-enabled", enabled);
    gsize size = 0; g_autofree char *data = g_key_file_to_data(file, &size, nullptr);
    g_autoptr(GError) failure = nullptr;
    if (!g_file_set_contents_full(destination.c_str(), data, size,
        static_cast<GFileSetContentsFlags>(G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE), 0600, &failure)) {
        error = failure ? failure->message : "保存失败。"; return false;
    }
    return true;
}

void collect_scope(GDBusConnection *connection, const std::string &scope, Snapshot &snapshot, GCancellable *cancel) {
    if (!connection) { snapshot.warnings.push_back(scope == "system" ? "无法连接系统服务管理器。" : "无法连接用户服务管理器。"); return; }
    g_autoptr(GError) error = nullptr;
    g_autoptr(GVariant) listed = call(connection, manager, manager_interface, "ListUnits", nullptr, cancel, &error);
    g_autoptr(GVariant) files = listed ? call(connection, manager, manager_interface, "ListUnitFiles", nullptr, cancel, &error) : nullptr;
    if (!listed || !files) { snapshot.warnings.push_back(scope == "system" ? "无法读取系统服务，请稍后刷新。" : "无法读取用户服务，请稍后刷新。"); return; }
    std::map<std::string, std::string> paths, descriptions, states, startup;
    g_autoptr(GVariant) units = g_variant_get_child_value(listed, 0);
    for (gsize i = 0; i < g_variant_n_children(units); ++i) {
        g_autoptr(GVariant) row = g_variant_get_child_value(units, i);
        auto field = [&](gsize index) { g_autoptr(GVariant) value = g_variant_get_child_value(row, index); return std::string(g_variant_get_string(value, nullptr)); };
        const auto id = field(0); paths[id] = field(6); descriptions[id] = field(1); states[id] = field(3);
    }
    g_autoptr(GVariant) unit_files = g_variant_get_child_value(files, 0);
    for (gsize i = 0; i < g_variant_n_children(unit_files); ++i) {
        g_autoptr(GVariant) row = g_variant_get_child_value(unit_files, i);
        const char *path = nullptr, *state = nullptr; g_variant_get(row, "(&s&s)", &path, &state);
        startup[fs::path(path).filename().string()] = state;
    }
    auto include_triggers = [&](Item &item, const Known *definition) {
        if (!definition || item.protected_item) return;
        for (const auto &trigger : definition->triggers) {
            const auto policy = startup.find(trigger);
            if (policy != startup.end() && (policy->second == "enabled" || policy->second == "disabled")) {
                item.can_enable = true; item.enabled |= policy->second == "enabled";
            }
            const auto running = states.find(trigger);
            if (!item.running && running != states.end() && (running->second == "active" || running->second == "activating")) {
                item.running = true; item.state = "listening";
                item.note = "触发器正在按需待命；停止服务会一并停止它们，自动启动设置保持不变。";
            }
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    for (const auto &[id, path] : paths) {
        if (!id.ends_with(".service") || id.starts_with("app-") || (!known(scope, id) && states[id] != "active" && states[id] != "failed" && states[id] != "activating")) continue;
        if (snapshot.items.size() >= 256 || (cancel && g_cancellable_is_cancelled(cancel)) || std::chrono::steady_clock::now() > deadline) break;
        Item item; item.scope = scope; item.id = id; item.name = descriptions[id]; item.purpose = "维持系统或用户会话运行，由系统管理。";
        if (const auto *definition = known(scope, id)) { item.name = definition->name; item.purpose = definition->purpose; item.protected_item = false; }
        else {
            static const std::map<std::string, std::pair<std::string, std::string>> core{
                {"NetworkManager.service", {"网络连接管理", "管理有线网络、Wi-Fi 连接和 DNS。"}},
                {"bluetooth.service", {"蓝牙连接", "连接蓝牙键盘、鼠标、手柄与耳机。"}},
                {"pipewire.service", {"音视频服务", "提供应用音频及屏幕共享所需的媒体管道。"}},
                {"pipewire-pulse.service", {"应用音频兼容服务", "将应用的 PulseAudio 音频请求接入系统音频服务。"}},
                {"wireplumber.service", {"音频设备管理", "管理音频设备、音量与应用音频路由。"}},
                {"polkit.service", {"系统授权服务", "验证管理员权限并处理系统操作授权。"}},
                {"dbus.service", {"系统消息总线", "提供应用与系统服务间的通信。"}},
                {"dbus-broker.service", {"系统消息总线", "提供应用与系统服务间的通信。"}},
                {"systemd-logind.service", {"登录与会话管理", "管理登录会话、设备访问、休眠与关机。"}},
                {"systemd-udevd.service", {"硬件设备管理", "识别硬件插拔并管理设备节点。"}},
                {"systemd-journald.service", {"系统日志", "记录系统与服务的运行日志。"}},
                {"spinel-proxy-route.service", {"系统代理路由", "维护桌面网络代理需要的路由规则。"}}
            };
            if (const auto found = core.find(id); found != core.end()) {
                item.name = found->second.first; item.purpose = found->second.second;
            }
            item.note = "系统服务保护：此处仅允许修改已识别的可选服务。";
        }
        item.startup_state = startup[id]; unit_state(connection, path, item, cancel); include_triggers(item, known(scope, id)); snapshot.items.push_back(std::move(item));
    }
    for (const auto &definition : optional_services) {
        if (scope != definition.scope || paths.contains(definition.id) || !startup.contains(definition.id)) continue;
        if ((cancel && g_cancellable_is_cancelled(cancel)) || std::chrono::steady_clock::now() > deadline) break;
        Item item; item.scope = scope; item.id = definition.id; item.name = definition.name; item.purpose = definition.purpose;
        item.protected_item = false; item.state = "inactive"; item.memory = 0; item.startup_state = startup[item.id];
        item.enabled = item.startup_state == "enabled"; item.can_enable = item.startup_state == "enabled" || item.startup_state == "disabled";
        item.can_run = false;
        std::string failure; const auto path = load_unit(connection, item.id, cancel, failure);
        if (!path.empty()) unit_state(connection, path, item, cancel);
        else item.note = "暂时无法读取服务状态。";
        include_triggers(item, &definition);
        snapshot.items.push_back(std::move(item));
    }
    if (scope == "user") {
        for (auto item : autostart_items()) {
            if ((cancel && g_cancellable_is_cancelled(cancel)) || std::chrono::steady_clock::now() > deadline) {
                snapshot.warnings.push_back("部分登录启动项暂未读取，请刷新重试。"); break;
            }
            if (const auto it = paths.find(autostart_unit(item.id)); it != paths.end()) unit_state(connection, it->second, item, cancel);
            snapshot.items.push_back(std::move(item));
        }
    }
}

bool change_service(GDBusConnection *connection, const std::string &scope, const std::string &unit,
                    const std::string &action, std::string &error, GCancellable *cancel, const std::string &filename) {
    error.clear();
    if (action != "start" && action != "stop" && action != "enable" && action != "disable") { error = "无效的操作。"; return false; }
    const auto *definition = known(scope, unit);
    if (!definition && filename.empty()) { error = "核心或未知服务受到保护，无法修改。"; return false; }
    if (!filename.empty()) {
        const auto items = autostart_items();
        const auto found = std::find_if(items.begin(), items.end(), [&](const Item &i) { return i.id == filename; });
        if (scope != "user" || found == items.end() || found->protected_item || unit != autostart_unit(filename) || (action != "start" && action != "stop")) {
            error = "此登录启动项受到保护。"; return false;
        }
    }
    if (!connection) { error = "无法连接服务管理器。"; return false; }
    if (!verify_identity(connection, scope, unit, filename, cancel, error, action == "stop")) return false;
    if (action == "enable" || action == "disable") {
        std::string ignored; const auto path = load_unit(connection, unit, cancel, ignored);
        g_autoptr(GVariant) props = properties(connection, path, unit_interface, cancel);
        const auto state = file_state(connection, unit, cancel);
        if (state.empty()) { error = "无法确认服务的自动启动状态。"; return false; }
        std::vector<std::string> names;
        if (state == "enabled" || state == "disabled") names.push_back(unit);
        for (const auto &trigger : definition->triggers) {
            std::string failure; const auto trigger_path = load_unit(connection, trigger, cancel, failure);
            if (trigger_path.empty()) continue;
            if (!verify_identity(connection, scope, trigger, {}, cancel, error)) return false;
            const auto policy = file_state(connection, trigger, cancel);
            if (policy == "enabled" || policy == "disabled") names.push_back(trigger);
        }
        if (names.empty()) { error = "此服务的启动方式由系统管理。"; return false; }
        std::vector<const char *> values; for (const auto &name : names) values.push_back(name.c_str()); values.push_back(nullptr);
        g_autoptr(GError) failure = nullptr;
        g_autoptr(GVariant) result = call(connection, manager, manager_interface, action == "enable" ? "EnableUnitFiles" : "DisableUnitFiles",
            action == "enable" ? g_variant_new("(^asbb)", values.data(), FALSE, FALSE) : g_variant_new("(^asb)", values.data(), FALSE), cancel, &failure, true);
        if (!result) { error = failure ? failure->message : "无法保存自动启动设置。"; return false; }
        return true;
    }
    std::string ignored; const auto unit_path = load_unit(connection, unit, cancel, ignored);
    g_autoptr(GVariant) props = unit_path.empty() ? nullptr : properties(connection, unit_path, unit_interface, cancel);
    if (!props || !boolean(props, action == "stop" ? "CanStop" : "CanStart")) {
        error = "此服务不允许手动启停。"; return false;
    }
    std::vector<std::string> targets;
    if (action == "stop" && definition) {
        for (const auto &trigger : definition->triggers) {
            std::string ignored; if (load_unit(connection, trigger, cancel, ignored).empty()) continue;
            if (!verify_identity(connection, scope, trigger, {}, cancel, error, true)) return false;
            targets.push_back(trigger);
        }
    }
    targets.push_back(unit);
    for (const auto &target : targets) {
        g_autoptr(GError) failure = nullptr;
        g_autoptr(GVariant) result = call(connection, manager, manager_interface, action == "start" ? "StartUnit" : "StopUnit",
            g_variant_new("(ss)", target.c_str(), "fail"), cancel, &failure, true);
        if (!result) { error = failure ? failure->message : "服务操作失败。"; return false; }
    }
    return true;
}

Snapshot collect(GCancellable *cancel) {
    Snapshot snapshot;
    for (const auto &[type, scope] : {std::pair{G_BUS_TYPE_SYSTEM, "system"}, std::pair{G_BUS_TYPE_SESSION, "user"}}) {
        if (cancel && g_cancellable_is_cancelled(cancel)) break;
        g_autoptr(GDBusConnection) connection = g_bus_get_sync(type, cancel, nullptr);
        collect_scope(connection, scope, snapshot, cancel);
    }
    if (std::none_of(snapshot.items.begin(), snapshot.items.end(), [](const Item &item) { return item.kind == "autostart"; })) {
        for (auto item : autostart_items()) snapshot.items.push_back(std::move(item));
    }
    // The compositor and IME may run directly from labwc rather than service units.
    for (const auto &[program, purpose] : std::map<std::string, std::string>{{"labwc", "显示桌面并管理窗口。"}, {"spinel-shell", "提供顶栏、Dock、桌面和系统浮层。"}, {"spinel-ime", "提供系统中文输入与键盘输入服务。"}}) {
        Item item; item.kind = "session"; item.scope = "user"; item.id = program; item.name = program; item.purpose = purpose;
        item.note = "桌面核心组件，运行与启动方式由系统管理。"; item.memory_kind = "进程 PSS（权限不足时使用 RSS）";
        uint64_t bytes = 0; bool measured = false; std::error_code ec;
        for (const auto &entry : fs::directory_iterator("/proc", ec)) {
            if (entry.path().filename().string().find_first_not_of("0123456789") != std::string::npos || read_first_line((entry.path() / "comm").string()) != program) continue;
            struct stat status{};
            if (::stat(entry.path().c_str(), &status) != 0 || status.st_uid != getuid()) continue;
            item.running = true;
            std::ifstream stats(entry.path() / "smaps_rollup"); std::string line; bool pss = false;
            while (std::getline(stats, line)) if (line.starts_with("Pss:")) { bytes += std::strtoull(line.c_str() + 4, nullptr, 10) * 1024; pss = measured = true; break; }
            if (!pss) {
                std::ifstream status(entry.path() / "status");
                while (std::getline(status, line)) if (line.starts_with("VmRSS:")) { bytes += std::strtoull(line.c_str() + 6, nullptr, 10) * 1024; measured = true; break; }
            }
        }
        item.state = item.running ? "active" : "inactive"; if (measured || !item.running) item.memory = bytes;
        snapshot.items.push_back(std::move(item));
    }
    return snapshot;
}
std::string to_json(const Snapshot &snapshot, bool ok, const std::string &message) {
    std::ostringstream out; out << "{\"ok\":" << (ok ? "true" : "false") << ",\"message\":\"" << json_escape(message) << "\",\"warnings\":[";
    for (size_t i = 0; i < snapshot.warnings.size(); ++i) { if (i) out << ','; out << '"' << json_escape(snapshot.warnings[i]) << '"'; }
    out << "],\"items\":[";
    for (size_t i = 0; i < snapshot.items.size(); ++i) {
        if (i) out << ',';
        const auto &item = snapshot.items[i];
        out << "{"; bool first = true;
        auto str = [&](const char *key, const std::string &value) { if (!first) out << ','; first = false; out << '"' << key << "\":\"" << json_escape(value) << '"'; };
        str("kind", item.kind); str("scope", item.scope); str("id", item.id); str("name", item.name); str("purpose", item.purpose); str("state", item.state);
        str("startup_state", item.startup_state); str("note", item.note); str("memory_kind", item.memory_kind);
        out << ",\"memory_bytes\":"; if (item.memory) out << *item.memory; else out << "null";
        out << ",\"running\":" << (item.running ? "true" : "false") << ",\"enabled\":" << (item.enabled ? "true" : "false")
            << ",\"protected\":" << (item.protected_item ? "true" : "false") << ",\"can_run\":" << (item.can_run ? "true" : "false")
            << ",\"can_enable\":" << (item.can_enable ? "true" : "false") << '}';
    }
    out << "]}"; return out.str();
}
}
