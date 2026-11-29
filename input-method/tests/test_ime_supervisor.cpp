#include "ime/supervisor.hpp"
#include "ime/runtime_support.hpp"
#include <gio/gio.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <chrono>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace {
std::vector<std::string> entries(const fs::path &path) {
    std::ifstream stream(path);
    std::vector<std::string> result;
    for (std::string line; std::getline(stream, line);) result.push_back(line);
    return result;
}
void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}
int worker(int argc, char **argv) {
    const std::string scenario = argv[2];
    const fs::path journal = argv[3];
    bool recovery = false;
    int fd = -1;
    for (int i = 4; i < argc; ++i) {
        if (std::string(argv[i]) == "--recover-preedit") recovery = true;
        else if (std::string(argv[i]) == "--ready-fd" && i + 1 < argc) fd = std::stoi(argv[++i]);
    }
    const auto attempt = entries(journal).size();
    { std::ofstream stream(journal, std::ios::app); stream << (recovery ? "recovery" : "fresh") << '\n'; }
    if (scenario.starts_with("fatal-")) return std::stoi(scenario.substr(6));
    if (scenario == "budget" || ((scenario == "transient" || scenario == "transient-crash") && attempt == 0)) return spinel::ime::temporary_start_failure;
    if (scenario == "deadline" && attempt == 0) { close(fd); sleep(10); return 1; }
    require(fd >= 3 && write(fd, "R", 1) == 1, "mock worker readiness failed");
    close(fd);
    if (scenario == "output") {
        std::cerr << std::string(spinel::ime::SessionLog::limit * 3 + 137, 'x') << "\nWORKER-TAIL\n";
        std::cout << "STDOUT-TAIL\n";
    }
    return (scenario == "runtime-budget" || (scenario == "crash" && attempt == 0) ||
            (scenario == "transient-crash" && attempt == 1)) ? 1 : 0;
}
struct Temporary {
    fs::path path;
    Temporary() {
        char name[] = "/tmp/spinel-ime-supervisor-XXXXXX";
        auto *value = mkdtemp(name);
        require(value, "cannot create private supervisor test state");
        path = value;
    }
    ~Temporary() { std::error_code error; fs::remove_all(path, error); }
};
std::string content(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}
void runtime_checks(const fs::path &root, const std::string &executable) {
    const auto log = root / "session.log";
    { std::ofstream old(log); old << std::string(spinel::ime::SessionLog::limit * 2, 'a') << "LEGACY-TAIL"; }
    { spinel::ime::SessionLog output(log); std::ostream stream(&output); stream << "NEW-LOG"; }
    require(content(log) == "NEW-LOG", "new log was not rotated after bounding legacy data");
    require(content(log.string() + ".1").ends_with("LEGACY-TAIL"), "legacy log tail was not retained");
    const auto target = root / "untouched";
    { std::ofstream stream(target); stream << "preserve"; }
    fs::create_symlink(target, root / "linked.log");
    bool rejected = false;
    try { spinel::ime::SessionLog linked(root / "linked.log"); } catch (...) { rejected = true; }
    require(rejected && content(target) == "preserve", "log followed a symlink");
    {
        const auto recovery = root / "rotation-recovery.log";
        spinel::ime::SessionLog output(recovery);
        std::ostream stream(&output);
        stream << std::string(spinel::ime::SessionLog::limit, 'a');
        { std::ofstream history(recovery.string() + ".1"); history << "history"; }
        fs::create_directory(recovery.string() + ".2");
        stream << "AFTER-ROTATION-FAILURE\n";
        require(stream.good() && content(recovery).ends_with("AFTER-ROTATION-FAILURE\n"),
                "rotation failure poisoned the log stream");
        require(fs::is_directory(recovery.string() + ".2"), "rotation replaced an unrelated directory");
        fs::remove(recovery.string() + ".2");
        stream << std::string(spinel::ime::SessionLog::limit, 'b') << "RECOVERED\n";
        require(stream.good() && content(recovery).ends_with("RECOVERED\n"), "logging did not recover after rotation failure");
        for (const auto &file : {recovery, fs::path(recovery.string()+".1"), fs::path(recovery.string()+".2")})
            require(fs::file_size(file) <= spinel::ime::SessionLog::limit, "degraded logging exceeded its cap");
    }

    // Real freedesktop protocol on a private bus, never the desktop bus.
    g_autoptr(GTestDBus) test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    require(bus, "cannot connect to private notification bus");
    g_autoptr(GVariant) named = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", "org.freedesktop.Notifications", 4u),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
    require(named, "cannot own private notification name");
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(
        "<node><interface name='org.freedesktop.Notifications'><method name='Notify'>"
        "<arg type='s' direction='in'/><arg type='u' direction='in'/><arg type='s' direction='in'/>"
        "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='as' direction='in'/>"
        "<arg type='a{sv}' direction='in'/><arg type='i' direction='in'/><arg type='u' direction='out'/>"
        "</method></interface></node>", nullptr);
    struct Notifications {
        int count = 0;
        bool reply = true;
        GDBusMethodInvocation *pending = nullptr;
    } notifications;
    static const GDBusInterfaceVTable table = {
        +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *,
            GDBusMethodInvocation *call, void *data) {
            auto &probe = *static_cast<Notifications *>(data);
            ++probe.count;
            if (!probe.reply) { probe.pending = G_DBUS_METHOD_INVOCATION(g_object_ref(call)); return; }
            g_dbus_method_invocation_return_value(call, g_variant_new("(u)", 1u));
        }, nullptr, nullptr, {}
    };
    const auto registration = g_dbus_connection_register_object(bus, "/org/freedesktop/Notifications", node->interfaces[0], &table, &notifications, nullptr, nullptr);
    require(registration, "cannot register private notification endpoint");
    const spinel::ime::SupervisorOptions options{root / "worker.log", true};
    require(spinel::ime::supervise_service({executable, "--worker", "fatal-1", (root / "notified").string()}, -1, options) == 1,
            "fatal worker was not reported");
    require(notifications.count == 1, "fatal service did not notify exactly once");
    require(spinel::ime::supervise_service({executable, "--worker", "output", (root / "logged").string()}, -1, options) == 0,
            "logged worker failed");
    require(notifications.count == 1, "clean stop generated a failure notification");
    require(content(options.log_file).ends_with("STDOUT-TAIL\n"), "worker log tail was lost at exit");
    for (const auto &file : {options.log_file, fs::path(options.log_file.string() + ".1"), fs::path(options.log_file.string() + ".2")}) {
        require(fs::file_size(file) <= spinel::ime::SessionLog::limit, "session log exceeded its size cap");
        struct stat status{};
        require(stat(file.c_str(), &status) == 0 && (status.st_mode & 0777) == 0600, "new log permissions are not private");
    }
    notifications.reply = false;
    const auto started = std::chrono::steady_clock::now();
    spinel::ime::notify_input_failure();
    require(std::chrono::steady_clock::now() - started < std::chrono::seconds(3), "unresponsive notification server blocked failure exit");
    require(notifications.count == 2 && notifications.pending, "unresponsive notification endpoint was not exercised");
    g_dbus_method_invocation_return_dbus_error(notifications.pending, "org.freedesktop.Notifications.Error.Test", "test complete");
    g_object_unref(notifications.pending);
    g_dbus_connection_unregister_object(bus, registration);
    g_dbus_connection_close_sync(bus, nullptr, nullptr);
    g_clear_object(&bus);
    g_test_dbus_down(test_bus);
}
}
int main(int argc, char **argv) {
    try {
        if (argc >= 4 && std::string(argv[1]) == "--worker") return worker(argc, argv);
        Temporary temporary;
        const auto executable = fs::read_symlink("/proc/self/exe").string();
        auto run = [&](const std::string &scenario, int expected, const std::vector<std::string> &attempts) {
            const auto journal = temporary.path / scenario;
            const auto status = spinel::ime::supervise_service({executable, "--worker", scenario, journal.string()}, -1);
            require(status == expected, "unexpected supervisor exit status");
            require(entries(journal) == attempts, "unexpected retry count or preedit recovery mode");
        };
        run("transient", 0, {"fresh", "fresh"});
        for (int code : {1, 2, 3, 4}) run("fatal-" + std::to_string(code), 1, {"fresh"});
        run("crash", 0, {"fresh", "recovery"});
        run("transient-crash", 0, {"fresh", "fresh", "recovery"});
        run("budget", 1, {"fresh", "fresh", "fresh", "fresh", "fresh", "fresh"});
        run("runtime-budget", 1, {"fresh", "recovery", "recovery", "recovery"});
        run("deadline", 0, {"fresh", "fresh"});
        runtime_checks(temporary.path, executable);
        std::cout << "PASS temporary startup retries, permanent errors, bounded retries, deadline and recovery ownership\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
