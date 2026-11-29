#include "test_harness.hpp"
#include "background_services.hpp"
#include <condition_variable>
#include <mutex>

namespace spinel_test {
namespace {
namespace bg = spinel::background;
struct Unit {
    std::string id, state = "active", startup = "enabled", source, cached_startup;
    uint64_t memory = 32 * 1024 * 1024;
    std::vector<std::string> required_by;
    Unit() = default;
    explicit Unit(std::string name, std::string active = "active", std::string policy = "enabled", std::string source_path = {})
        : id(std::move(name)), state(std::move(active)), startup(std::move(policy)), source(std::move(source_path)) {}
};
class PrivateManager {
    std::string old_bus = std::getenv("DBUS_SESSION_BUS_ADDRESS") ? std::getenv("DBUS_SESSION_BUS_ADDRESS") : "";
    GTestDBus *bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    GMainContext *context = nullptr; GMainLoop *loop = nullptr;
    std::thread thread; std::mutex ready_mutex; std::condition_variable ready_cv; bool ready = false;
public:
    std::mutex mutex; std::map<std::string, Unit> units;
    std::vector<std::pair<std::string, std::vector<std::string>>> changes;
    GDBusConnection *client = nullptr;
    bool interactive = true;
    std::string path(const std::string &id) { return "/org/freedesktop/systemd1/unit/u" + std::to_string(std::hash<std::string>{}(id)); }
    PrivateManager(std::vector<Unit> initial) {
        for (auto &unit : initial) units.emplace(unit.id, std::move(unit));
        g_test_dbus_up(bus);
        const std::string address = g_test_dbus_get_bus_address(bus);
        thread = std::thread([&, address] {
            context = g_main_context_new(); g_main_context_push_thread_default(context); loop = g_main_loop_new(context, FALSE);
            g_autoptr(GDBusConnection) service = g_dbus_connection_new_for_address_sync(address.c_str(),
                static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION), nullptr, nullptr, nullptr);
            g_autoptr(GVariant) name = g_dbus_connection_call_sync(service, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                g_variant_new("(su)", "org.freedesktop.systemd1", 0u), nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
            const char *xml = R"(<node><interface name='org.freedesktop.systemd1.Manager'>
                <method name='ListUnits'><arg type='a(ssssssouso)' direction='out'/></method>
                <method name='ListUnitFiles'><arg type='a(ss)' direction='out'/></method>
                <method name='LoadUnit'><arg type='s' direction='in'/><arg type='o' direction='out'/></method>
                <method name='GetUnitFileState'><arg type='s' direction='in'/><arg type='s' direction='out'/></method>
                <method name='StartUnit'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='o' direction='out'/></method>
                <method name='StopUnit'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='o' direction='out'/></method>
                <method name='EnableUnitFiles'><arg type='as' direction='in'/><arg type='b' direction='in'/><arg type='b' direction='in'/><arg type='b' direction='out'/><arg type='a(sss)' direction='out'/></method>
                <method name='DisableUnitFiles'><arg type='as' direction='in'/><arg type='b' direction='in'/><arg type='a(sss)' direction='out'/></method>
                </interface><interface name='org.freedesktop.systemd1.Unit'>
                <property name='Id' type='s' access='read'/><property name='ActiveState' type='s' access='read'/>
                <property name='UnitFileState' type='s' access='read'/><property name='SourcePath' type='s' access='read'/>
                <property name='CanStart' type='b' access='read'/><property name='CanStop' type='b' access='read'/>
                <property name='RequiredBy' type='as' access='read'/>
                </interface><interface name='org.freedesktop.systemd1.Service'><property name='MemoryCurrent' type='t' access='read'/></interface></node>)";
            g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(xml, nullptr);
            static const GDBusInterfaceVTable vtable{
                +[](GDBusConnection *, const char *, const char *, const char *, const char *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data) {
                    auto &self = *static_cast<PrivateManager *>(data); std::lock_guard lock(self.mutex);
                    const std::string op = method;
                    if (op == "ListUnits") {
                        GVariantBuilder rows; g_variant_builder_init(&rows, G_VARIANT_TYPE("a(ssssssouso)"));
                        for (const auto &[id, u] : self.units) g_variant_builder_add(&rows, "(ssssssouso)", id.c_str(), id.c_str(), "loaded", u.state.c_str(), "running", "", self.path(id).c_str(), 0u, "", "/");
                        g_dbus_method_invocation_return_value(invocation, g_variant_new("(a(ssssssouso))", &rows)); return;
                    }
                    if (op == "ListUnitFiles") {
                        GVariantBuilder rows; g_variant_builder_init(&rows, G_VARIANT_TYPE("a(ss)"));
                        for (const auto &[id, u] : self.units) g_variant_builder_add(&rows, "(ss)", id.c_str(), u.startup.c_str());
                        g_dbus_method_invocation_return_value(invocation, g_variant_new("(a(ss))", &rows)); return;
                    }
                    if (op == "GetUnitFileState") {
                        const char *id; g_variant_get(params, "(&s)", &id);
                        g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", self.units[id].startup.c_str())); return;
                    }
                    if (op == "LoadUnit") {
                        const char *id; g_variant_get(params, "(&s)", &id);
                        if (!self.units.contains(id)) { g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.systemd1.NoSuchUnit", "Not installed"); return; }
                        g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", self.path(id).c_str())); return;
                    }
                    self.interactive &= (g_dbus_message_get_flags(g_dbus_method_invocation_get_message(invocation)) & G_DBUS_MESSAGE_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION) != 0;
                    std::vector<std::string> ids;
                    if (op == "StartUnit" || op == "StopUnit") {
                        const char *id, *mode; g_variant_get(params, "(&s&s)", &id, &mode);
                        EXPECT(std::string(mode) == "fail"); ids.emplace_back(id); self.units[id].state = op == "StartUnit" ? "active" : "inactive";
                        self.changes.emplace_back(op, ids); g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", "/org/freedesktop/systemd1/job/1")); return;
                    }
                    g_autoptr(GVariant) names = g_variant_get_child_value(params, 0);
                    for (gsize i = 0; i < g_variant_n_children(names); ++i) { g_autoptr(GVariant) id = g_variant_get_child_value(names, i); ids.emplace_back(g_variant_get_string(id, nullptr)); self.units[ids.back()].startup = op == "EnableUnitFiles" ? "enabled" : "disabled"; }
                    g_autoptr(GVariant) runtime = g_variant_get_child_value(params, 1); EXPECT(!g_variant_get_boolean(runtime));
                    if (op == "EnableUnitFiles") { g_autoptr(GVariant) force = g_variant_get_child_value(params, 2); EXPECT(!g_variant_get_boolean(force)); }
                    self.changes.emplace_back(op, ids); GVariantBuilder changes; g_variant_builder_init(&changes, G_VARIANT_TYPE("a(sss)"));
                    g_dbus_method_invocation_return_value(invocation, op == "EnableUnitFiles" ? g_variant_new("(ba(sss))", TRUE, &changes) : g_variant_new("(a(sss))", &changes));
                },
                +[](GDBusConnection *, const char *, const char *path, const char *, const char *property, GError **, gpointer data) -> GVariant * {
                    auto &self = *static_cast<PrivateManager *>(data); std::lock_guard lock(self.mutex);
                    for (const auto &[id, unit] : self.units) if (self.path(id) == path) {
                        const std::string key = property;
                        if (key == "Id") return g_variant_new_string(unit.id.c_str());
                        if (key == "ActiveState") return g_variant_new_string(unit.state.c_str());
                        if (key == "UnitFileState") return g_variant_new_string((unit.cached_startup.empty() ? unit.startup : unit.cached_startup).c_str());
                        if (key == "SourcePath") return g_variant_new_string(unit.source.c_str());
                        if (key == "MemoryCurrent") return g_variant_new_uint64(unit.memory);
                        if (key == "CanStart" || key == "CanStop") return g_variant_new_boolean(true);
                        if (key == "RequiredBy") { std::vector<const char *> names; for (const auto &name : unit.required_by) names.push_back(name.c_str()); return g_variant_new_strv(names.data(), names.size()); }
                    }
                    return nullptr;
                }, nullptr, {nullptr}
            };
            std::vector<guint> registrations;
            registrations.push_back(g_dbus_connection_register_object(service, "/org/freedesktop/systemd1", info->interfaces[0], &vtable, this, nullptr, nullptr));
            for (const auto &[id, _] : units) for (int i : {1, 2}) registrations.push_back(g_dbus_connection_register_object(service, path(id).c_str(), info->interfaces[i], &vtable, this, nullptr, nullptr));
            { std::lock_guard lock(ready_mutex); ready = true; } ready_cv.notify_one(); g_main_loop_run(loop);
            for (const auto registration : registrations) g_dbus_connection_unregister_object(service, registration);
            g_main_loop_unref(loop); g_main_context_pop_thread_default(context); g_main_context_unref(context);
        });
        { std::unique_lock lock(ready_mutex); ready_cv.wait(lock, [&] { return ready; }); }
        client = g_dbus_connection_new_for_address_sync(address.c_str(), static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION), nullptr, nullptr, nullptr);
    }
    ~PrivateManager() { g_object_unref(client); g_main_context_invoke(context, +[](gpointer loop) -> gboolean { g_main_loop_quit(static_cast<GMainLoop *>(loop)); return G_SOURCE_REMOVE; }, loop); thread.join(); g_test_dbus_down(bus); g_object_unref(bus); if (!old_bus.empty()) setenv("DBUS_SESSION_BUS_ADDRESS", old_bus.c_str(), 1); else unsetenv("DBUS_SESSION_BUS_ADDRESS"); }
};
}

void run_background_tests() {
    const fs::path config = fs::path(std::getenv("XDG_CONFIG_HOME")) / "autostart";
    fs::create_directories(config);
    const auto file = config / "Fixture App.desktop";
    EXPECT(write_text_file(file.string(), "[Desktop Entry]\nType=Application\nName=Fixture App\nComment=Private login fixture\nExec=/usr/bin/true\nX-GNOME-Autostart-enabled=true\n"));
    const auto protected_file = config / "org.spinelos.input.desktop";
    EXPECT(write_text_file(protected_file.string(), "[Desktop Entry]\nType=Application\nName=Input\nExec=spinel-ime\n"));
    std::string error;
    EXPECT(bg::autostart_unit("Fixture App.desktop") == "app-Fixture\\x20App@autostart.service");
    EXPECT(bg::autostart_unit("../escape.desktop").empty());
    EXPECT(!bg::set_autostart("../escape.desktop", false, error));
    EXPECT(!bg::set_autostart("org.spinelos.input.desktop", false, error));
    EXPECT(write_text_file((config / "wrapped.desktop").string(), "[Desktop Entry]\nType=Application\nName=Wrapped\nExec=env -u EXAMPLE spinel-ime\n"));
    EXPECT(!bg::set_autostart("wrapped.desktop", false, error));
    EXPECT(write_text_file((config / "missing.desktop").string(), "[Desktop Entry]\nType=Application\nName=Removed application\nExec=spinel-test-application-not-installed\nTryExec=spinel-test-application-not-installed\n"));
    EXPECT(bg::set_autostart("missing.desktop", false, error));
    EXPECT(!bg::set_autostart("missing.desktop", true, error));
    EXPECT(bg::set_autostart("Fixture App.desktop", false, error));
    EXPECT(read_first_line(file.string()) == "[Desktop Entry]");
    auto items = bg::autostart_items();
    auto lookup = [&](const auto &rows, const std::string &id) -> bg::Item { for (const auto &item : rows) if (item.id == id) return item; return {}; };
    EXPECT(!lookup(items, "Fixture App.desktop").enabled);
    EXPECT(bg::set_autostart("Fixture App.desktop", true, error));
    EXPECT(lookup(bg::autostart_items(), "Fixture App.desktop").enabled);
    const auto external = config.parent_path() / "external.desktop"; EXPECT(write_text_file(external.string(), "[Desktop Entry]\nType=Application\nName=External\nExec=/usr/bin/true\n"));
    fs::create_symlink(external, config / "linked.desktop"); EXPECT(!bg::set_autostart("linked.desktop", false, error));
    EXPECT(bg::manageable_service("system", "docker.service"));
    EXPECT(!bg::manageable_service("user", "docker.service"));
    EXPECT(!bg::manageable_service("system", "NetworkManager.service"));
    PrivateManager fake({Unit{"docker.service"}, Unit{"docker.socket"}, Unit{"NetworkManager.service"}, Unit{"containerd.service"}, Unit{bg::autostart_unit("Fixture App.desktop"), "active", "generated", file.string()}});
    const auto bus = fake.client;
    bg::Snapshot snapshot; bg::collect_scope(bus, "system", snapshot);
    const auto docker = lookup(snapshot.items, "docker.service"), network = lookup(snapshot.items, "NetworkManager.service");
    EXPECT(docker.can_run && docker.can_enable && docker.memory == 32 * 1024 * 1024);
    EXPECT(network.protected_item && !network.can_run && !network.can_enable);
    EXPECT(!bg::change_service(bus, "system", "NetworkManager.service", "stop", error));
    EXPECT(!bg::change_service(bus, "system", "docker.service;evil", "start", error));
    EXPECT(!bg::change_service(bus, "system", "docker.service", "restart", error));
    EXPECT(fake.changes.empty());
    EXPECT(bg::change_service(bus, "system", "docker.service", "disable", error));
    EXPECT(fake.changes.size() == 1 && fake.changes.back().first == "DisableUnitFiles");
    EXPECT(fake.changes.back().second == std::vector<std::string>({"docker.service", "docker.socket"}));
    EXPECT(fake.units["docker.service"].state == "active");
    { std::lock_guard lock(fake.mutex); fake.units["docker.service"].cached_startup = "enabled"; }
    snapshot = {}; bg::collect_scope(bus, "system", snapshot);
    EXPECT(!lookup(snapshot.items, "docker.service").enabled);
    EXPECT(bg::change_service(bus, "system", "docker.service", "stop", error));
    EXPECT(fake.units["docker.service"].startup == "disabled");
    EXPECT(fake.changes[1].first == "StopUnit" && fake.changes[1].second[0] == "docker.socket");
    EXPECT(fake.changes[2].first == "StopUnit" && fake.changes[2].second[0] == "docker.service");
    EXPECT(bg::change_service(bus, "system", "docker.service", "enable", error));
    EXPECT(fake.units["docker.service"].state == "inactive");
    EXPECT(bg::change_service(bus, "system", "docker.service", "start", error));
    EXPECT(fake.units["docker.service"].startup == "enabled");
    {
        std::lock_guard lock(fake.mutex); fake.units["docker.service"].required_by = {"NetworkManager.service"};
    }
    auto before = fake.changes.size(); EXPECT(!bg::change_service(bus, "system", "docker.service", "stop", error)); EXPECT(fake.changes.size() == before);
    {
        std::lock_guard lock(fake.mutex); fake.units["docker.service"].required_by.clear(); fake.units["containerd.service"].required_by = {"docker.service"}; fake.units["docker.service"].required_by = {"NetworkManager.service"};
    }
    EXPECT(!bg::change_service(bus, "system", "containerd.service", "stop", error)); EXPECT(fake.changes.size() == before);
    {
        std::lock_guard lock(fake.mutex); fake.units["docker.service"].id = "NetworkManager.service"; fake.units["docker.service"].required_by.clear();
    }
    EXPECT(!bg::change_service(bus, "system", "docker.service", "disable", error)); EXPECT(fake.changes.size() == before);
    {
        std::lock_guard lock(fake.mutex); fake.units["docker.service"].id = "docker.service"; fake.units["docker.service"].memory = G_MAXUINT64;
    }
    snapshot = {}; bg::collect_scope(bus, "system", snapshot); EXPECT(!lookup(snapshot.items, "docker.service").memory.has_value());
    EXPECT(bg::to_json(snapshot).find("\"memory_bytes\":null") != std::string::npos);
    EXPECT(bg::change_service(bus, "user", bg::autostart_unit("Fixture App.desktop"), "stop", error, nullptr, "Fixture App.desktop"));
    EXPECT(lookup(bg::autostart_items(), "Fixture App.desktop").enabled);
    EXPECT(bg::set_autostart("Fixture App.desktop", false, error));
    EXPECT(fake.units[bg::autostart_unit("Fixture App.desktop")].state == "inactive");
    {
        std::lock_guard lock(fake.mutex);
        fake.units["docker.service"].startup = "static"; fake.units["docker.service"].state = "inactive";
        fake.units["docker.socket"].state = "active"; fake.units["docker.socket"].startup = "enabled";
    }
    snapshot = {}; bg::collect_scope(bus, "system", snapshot);
    EXPECT(lookup(snapshot.items, "docker.service").enabled && lookup(snapshot.items, "docker.service").can_enable);
    EXPECT(lookup(snapshot.items, "docker.service").state == "listening");
    EXPECT(bg::change_service(bus, "system", "docker.service", "disable", error));
    EXPECT(fake.changes.back().second == std::vector<std::string>({"docker.socket"}));
    EXPECT(fake.units["docker.socket"].state == "active");
    EXPECT(fake.interactive);
    fs::remove_all(config); fs::remove(external);
}
}
