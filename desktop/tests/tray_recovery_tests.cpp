#include "shell/sni_tray.hpp"
#include "app_launch_outcome.hpp"
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>

namespace fs = std::filesystem;
int failures = 0;
#define CHECK(value) do { if (!(value)) { std::cerr << "FAIL " << __LINE__ << ": " #value "\n"; ++failures; } } while (0)
template<class Predicate> bool until(Predicate predicate, int ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
}
struct Provider {
    GDBusConnection *bus;
    GDBusNodeInfo *node;
    guint object = 0;
    std::string id;
    Provider(const char *address, std::string value, bool export_item = true) : id(std::move(value)) {
        const auto flags = static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION);
        bus = g_dbus_connection_new_for_address_sync(address, flags, nullptr, nullptr, nullptr);
        if (!bus) std::abort();
        node = g_dbus_node_info_new_for_xml("<node><interface name='org.kde.StatusNotifierItem'>"
            "<property name='Id' type='s' access='read'/><property name='Status' type='s' access='read'/>"
            "</interface></node>", nullptr);
        static const GDBusInterfaceVTable table = {nullptr,
            +[](GDBusConnection *, const char *, const char *, const char *, const char *name, GError **, gpointer data) -> GVariant * {
                auto &self = *static_cast<Provider *>(data);
                return g_variant_new_string(g_str_equal(name, "Id") ? self.id.c_str() : "Active");
            }, nullptr, {nullptr}};
        if (export_item) object = g_dbus_connection_register_object(bus, "/StatusNotifierItem", node->interfaces[0], &table, this, nullptr, nullptr);
    }
    void name(const char *name, bool take = true) {
        g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", take ? "RequestName" : "ReleaseName",
            take ? g_variant_new("(su)", name, 4u) : g_variant_new("(s)", name), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, nullptr);
        CHECK(reply != nullptr);
        if (reply) { guint code = 0; g_variant_get(reply, "(u)", &code); CHECK(code == 1 || (take && code == 4)); }
    }
    void register_item(const std::string &service) {
        bool done = false;
        g_dbus_connection_call(bus, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
            "RegisterStatusNotifierItem", g_variant_new("(s)", service.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 1500, nullptr,
            +[](GObject *source, GAsyncResult *result, gpointer data) {
                g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, nullptr);
                CHECK(reply != nullptr); *static_cast<bool *>(data) = true;
            }, &done);
        CHECK(until([&] { return done; }));
    }
    ~Provider() {
        if (object) g_dbus_connection_unregister_object(bus, object);
        g_dbus_connection_close_sync(bus, nullptr, nullptr); g_object_unref(bus); g_dbus_node_info_unref(node);
    }
};
bool items(std::initializer_list<const char *> expected) {
    const auto actual = list_sni_tray_items();
    if (actual.size() != expected.size()) return false;
    for (const auto *id : expected)
        if (std::none_of(actual.begin(), actual.end(), [id](const auto &item) { return item.id == id; })) return false;
    return true;
}
void test_handoff(const fs::path &root) {
    const std::vector<std::string> direct{"/usr/bin/bytedance-feishu-stable", "--ozone-platform=wayland"};
    CHECK(!capture_app_handoff(direct)); // cold launch
    const auto executable = root / "feishu";
    fs::copy_file("/bin/sleep", executable); fs::permissions(executable, fs::perms::owner_all);
    const auto pid = fork();
    if (!pid) { execl(executable.c_str(), "feishu", "30", nullptr); _exit(127); }
    CHECK(pid > 0); if (pid <= 0) return;
    CHECK(until([&] { std::error_code ec; return fs::read_symlink(fs::path("/proc") / std::to_string(pid) / "exe", ec) == executable; }));
    const auto profile = root / "config/LarkShell"; fs::create_directories(profile);
    char hostname[256]{}; gethostname(hostname, sizeof(hostname) - 1);
    fs::create_symlink(std::string(hostname) + "-" + std::to_string(pid), profile / "SingletonLock");
    fs::create_symlink("cookie-before", profile / "SingletonCookie");
    const auto proof = capture_app_handoff(direct); CHECK(static_cast<bool>(proof));
    if (proof) { CHECK(proof(34, 0)); CHECK(!proof(42, 0)); CHECK(!proof(127, 0)); CHECK(!proof(34, SIGSEGV)); }
    const std::vector<std::string> wrapped{"distrobox-enter", "-n", "fixture", "--", "env", "-u", "XMODIFIERS",
        "GTK_IM_MODULE=wayland", "/usr/bin/bytedance-feishu-stable", "--enable-wayland-ime"};
    CHECK(static_cast<bool>(capture_app_handoff(wrapped)));
    CHECK(!capture_app_handoff({"echo", "feishu"}));
    CHECK(!capture_app_handoff({"env", "HOME=/elsewhere", "feishu"}));
    CHECK(!capture_app_handoff({"env", "-u", "HOME", "feishu"}));
    CHECK(!capture_app_handoff({"distrobox-enter", "--additional-flags", "--env HOME=/elsewhere", "--", "feishu"}));
    CHECK(!capture_app_handoff({"feishu", "--user-data-dir=/elsewhere"}));
    CHECK(!capture_app_handoff({"other-app"}));
    fs::remove(profile / "SingletonCookie"); fs::create_symlink("cookie-after", profile / "SingletonCookie");
    if (proof) CHECK(!proof(34, 0));
    const auto fresh = capture_app_handoff(direct);
    kill(pid, SIGTERM); waitpid(pid, nullptr, 0);
    if (fresh) CHECK(!fresh(34, 0));
    CHECK(!capture_app_handoff(direct)); // stale lock
}
int main() {
    g_autofree char *temporary = g_dir_make_tmp("spinel-tray-recovery-XXXXXX", nullptr);
    if (!temporary) return 2;
    const fs::path root(temporary); fs::create_directories(root / "config");
    g_setenv("HOME", temporary, TRUE); g_setenv("XDG_CONFIG_HOME", (root / "config").c_str(), TRUE);
    g_setenv("XDG_STATE_HOME", (root / "state").c_str(), TRUE); g_setenv("SPINEL_TEST_ISOLATED", "1", TRUE);
    test_handoff(root);
    g_autoptr(GTestDBus) private_bus = g_test_dbus_new(G_TEST_DBUS_NONE); g_test_dbus_up(private_bus);
    {
        const char *address = g_test_dbus_get_bus_address(private_bus);
        Provider kde(address, "kde"), freedesktop(address, "freedesktop"), invalid(address, "invalid", false);
        kde.name("org.kde.StatusNotifierItem-100-1"); freedesktop.name("org.freedesktop.StatusNotifierItem-101-1");
        invalid.name("org.kde.StatusNotifierItem-102-1");
        init_sni_tray(nullptr, nullptr); CHECK(until([] { return items({"kde", "freedesktop"}); }));
        kde.register_item("org.kde.StatusNotifierItem-100-1"); kde.register_item("/StatusNotifierItem");
        CHECK(until([] { return items({"kde", "freedesktop"}); }));
        Provider late(address, "late"); late.name("org.kde.StatusNotifierItem-103-1");
        CHECK(until([] { return items({"kde", "freedesktop", "late"}); }));
        late.name("org.kde.StatusNotifierItem-103-1", false);
        CHECK(until([] { return items({"kde", "freedesktop"}); }));
        Provider replacement(address, "replacement"); replacement.name("org.kde.StatusNotifierItem-103-1");
        CHECK(until([] { return items({"kde", "freedesktop", "replacement"}); }));
        // Providers intentionally do not register again when the watcher restarts.
        shutdown_sni_tray(); init_sni_tray(nullptr, nullptr);
        CHECK(until([] { return items({"kde", "freedesktop", "replacement"}); }));
        // Tear down with discovery callbacks still queued, then reinitialize.
        shutdown_sni_tray(); init_sni_tray(nullptr, nullptr); shutdown_sni_tray(); init_sni_tray(nullptr, nullptr);
        CHECK(until([] { return items({"kde", "freedesktop", "replacement"}); }));
        replacement.name("org.kde.StatusNotifierItem-103-1", false);
        CHECK(until([] { return items({"kde", "freedesktop"}); }));
        shutdown_sni_tray();
    }
    {
        Provider external(g_test_dbus_get_bus_address(private_bus), "external");
        external.name("org.kde.StatusNotifierItem-104-1");
        CHECK(until([&] {
            g_autoptr(GVariant) reply = g_dbus_connection_call_sync(external.bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", "org.kde.StatusNotifierWatcher"),
                G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, nullptr);
            gboolean owned = TRUE; if (reply) g_variant_get(reply, "(b)", &owned); return !owned;
        }));
        g_autoptr(GDBusNodeInfo) watcher = g_dbus_node_info_new_for_xml("<node><interface name='org.kde.StatusNotifierWatcher'>"
            "<method name='RegisterStatusNotifierHost'><arg type='s' direction='in'/></method>"
            "<property name='RegisteredStatusNotifierItems' type='as' access='read'/></interface></node>", nullptr);
        static const GDBusInterfaceVTable table = {
            +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, GDBusMethodInvocation *call, gpointer) {
                g_dbus_method_invocation_return_value(call, nullptr);
            },
            +[](GDBusConnection *, const char *, const char *, const char *, const char *, GError **, gpointer data) -> GVariant * {
                (void)data;
                const char *entries[] = {"org.kde.StatusNotifierItem-104-1/StatusNotifierItem", nullptr};
                return g_variant_new_strv(entries, -1);
            }, nullptr, {nullptr}};
        const auto registration = g_dbus_connection_register_object(external.bus, "/StatusNotifierWatcher", watcher->interfaces[0], &table, &external, nullptr, nullptr);
        CHECK(registration != 0); external.name("org.kde.StatusNotifierWatcher");
        init_sni_tray(nullptr, nullptr); CHECK(until([] { return items({"external"}); }));
        external.name("org.kde.StatusNotifierWatcher", false);
        CHECK(until([] {
            const auto current = list_sni_tray_items();
            return items({"external"}) && current[0].bus_name.starts_with(':');
        }));
        shutdown_sni_tray(); g_dbus_connection_unregister_object(external.bus, registration);
    }
    while (g_main_context_iteration(nullptr, FALSE)) {}
    g_test_dbus_down(private_bus); fs::remove_all(root);
    if (!failures) std::cout << "PASS tray discovery/restart/deduplication/owner loss and scoped handoff evidence\n";
    return failures ? 1 : 0;
}
