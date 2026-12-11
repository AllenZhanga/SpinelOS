#include "ime_editor_test_support.hpp"
#include "ime/control.hpp"
#include <gio/gio.h>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>

namespace {
using namespace spinel::ime::testing;
using namespace spinel::ime;

std::string read(const std::filesystem::path &path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), {}};
}
void absent() {
    const auto state = query_native_input();
    require(!state.present && !state.running, "status query reported a missing input service as present");
    const auto *marker = std::getenv("SPINEL_IME_AUTOSTART_MARKER");
    require(marker && !std::filesystem::exists(marker), "status query auto-started an input backend");
}
void reject(GDBusConnection *bus, GVariantBuilder &builder) {
    g_autoptr(GError) error = nullptr;
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(bus, control_name, control_path, control_interface, "SetPreferences",
        g_variant_new("(a{sv})", &builder), G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, &error);
    require(!result && g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS), "invalid preference patch was accepted");
}
}

int main(int argc, char **argv) {
    if (argc != 4 && argc != 5) return 2;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR"), *config = std::getenv("XDG_CONFIG_HOME");
        require(runtime && config, "isolated input test directories are missing");
        const auto path = std::filesystem::path(config) / "spinel-ime/config.conf";
        const auto personal = (std::filesystem::path(runtime) / "control-personal.log").string();
        const auto socket = (std::filesystem::path(runtime) / "control-gtk.sock").string();
        absent();
        Child service; service.start(argv[1], argv[2], personal);
        auto state = query_native_input();
        require(state.present && state.running && state.chinese && state.dictionary_entries > 0, "native status is incomplete");
        require(!std::filesystem::exists(path), "status query unexpectedly wrote preferences");
        const char *tool = std::getenv("SPINEL_IME_TEST_CONTROL_TOOL");
        require(tool, "standalone control tool is missing");
        auto cli = [&](std::vector<std::string> arguments, int expected = 0) {
            arguments.insert(arguments.begin(), tool);
            Child process; process.start_args(arguments);
            const auto status = process.stop(0);
            require(WIFEXITED(status) && WEXITSTATUS(status) == expected, "standalone control command failed");
        };
        cli({"status"}); cli({"english"}); require(!query_native_input().chinese, "CLI did not select English");
        cli({"toggle"}); require(query_native_input().chinese, "CLI did not switch back to Chinese");
        cli({"set", "page-size", "5"}); require(query_native_input().preferences.page_size == 5, "CLI did not set candidate count");
        cli({"set", "fuzzy-pinyin", "on"}); require(query_native_input().preferences.fuzzy_pinyin, "CLI did not enable fuzzy pinyin");
        cli({"set", "fuzzy-pinyin", "off"}); require(!query_native_input().preferences.fuzzy_pinyin, "CLI did not disable fuzzy pinyin");
        cli({"set", "page-size", "10"}, 2); require(query_native_input().preferences.page_size == 5, "invalid CLI arguments changed settings");
        const auto launch_probe = (std::filesystem::path(__FILE__).parent_path() / "ime_launch_probe.py").string();
        const auto launch_result = (std::filesystem::path(runtime) / "launch-result").string();
        const std::string literal = "spaces 'quotes' ; $(touch should-not-exist) `literal`";
        for (const auto *mode : {"gtk-wayland", "electron-wayland"}) {
            // Simulate an old launcher/session leaking GTK-specific overrides.
            for (const auto *key : {"GTK_IM_MODULE", "GTK_IM_MODULE_FILE", "SPINEL_IME_GTK3_DIRECT_KEYS", "XMODIFIERS"})
                setenv(key, "obsolete-test-override", 1);
            cli({"launch", mode, "--", "/usr/bin/python3", launch_probe, mode, launch_result, literal});
            require(read(launch_result) == literal, "launcher changed literal application arguments");
        }
        for (const auto *key : {"GTK_IM_MODULE", "GTK_IM_MODULE_FILE", "SPINEL_IME_GTK3_DIRECT_KEYS", "XMODIFIERS"})
            unsetenv(key);
        cli({"launch", "electron-x11", "--", "/usr/bin/true"}, 1);
        cli({"launch", "electron-wayland", "--", "/usr/bin/true", "--ozone-platform=x11"}, 2);
        std::cout << "PASS standalone application launch environment and literal arguments\n";
        if (argc == 5) {
            Child system_probe; system_probe.start_args({argv[4], "--suite", "sys-native-ime"});
            const auto system_status = system_probe.stop(0);
            require(WIFEXITED(system_status) && WEXITSTATUS(system_status) == 0, "shell input controls failed against the native service");
        }
        g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        require(bus, "cannot connect input control client");
        int signals = 0;
        const auto subscription = g_dbus_connection_signal_subscribe(bus, control_name, control_interface, "StateChanged", control_path,
            nullptr, G_DBUS_SIGNAL_FLAGS_NONE, +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, void *data) {
                ++*static_cast<int *>(data);
            }, &signals, nullptr);
        Injector injector; injector.initialize();
        Child application; application.start_args({argv[3], "--socket", socket});
        expect(injector, socket, "ready", "1", "GTK input field did not become active");
        injector.type("shurufa");
        expect(injector, socket, "preedit", "shurufa", "composition did not start before preference update");
        std::string error;
        PreferencePatch patch; patch.page_size = 3; patch.shift_switch = false;
        require(set_native_input_preferences(patch, error), "cannot update native candidate preferences");
        state = query_native_input();
        require(state.preferences.page_size == 3 && !state.preferences.shift_switch, "live preferences were not applied");
        require(request(socket, "preedit") == "shurufa", "changing candidate preferences canceled composition");
        injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入法", "confirmation failed after preference update");
        request(socket, "clear"); pump(injector, 30);
        injector.tap(KEY_LEFTSHIFT); injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入法", "disabled Shift still switched input mode");
        patch = {}; patch.shift_switch = true;
        require(set_native_input_preferences(patch, error), "cannot enable Shift switching");
        request(socket, "clear"); pump(injector, 30);
        injector.tap(KEY_LEFTSHIFT); injector.type("abc");
        expect(injector, socket, "text", "abc", "enabled Shift did not switch to English");
        require(!query_native_input().chinese, "control status missed keyboard language switch");
        require(set_native_input_mode(true, error), "cannot switch to Chinese through control service");
        request(socket, "clear"); pump(injector, 30);
        injector.type("shurufa"); expect(injector, socket, "preedit", "shurufa", "Chinese mode did not resume");
        require(set_native_input_mode(false, error), "cannot switch to English through control service");
        expect(injector, socket, "text", "shurufa", "mode switch lost unconverted input");
        while (g_main_context_iteration(nullptr, FALSE)) {}
        require(signals >= 2, "input state changes did not emit notifications");
        g_dbus_connection_signal_unsubscribe(bus, subscription);
        std::cout << "PASS live control, candidate preferences, keyboard mode and change notifications\n";

        const auto before = read(path);
        const auto preferences = query_native_input().preferences;
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&builder, "{sv}", "page_size", g_variant_new_uint32(2)); reject(bus, builder);
        g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&builder, "{sv}", "page_size", g_variant_new_string("3")); reject(bus, builder);
        g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&builder, "{sv}", "page_size", g_variant_new_uint32(9));
        g_variant_builder_add(&builder, "{sv}", "unexpected", g_variant_new_boolean(true)); reject(bus, builder);
        g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&builder, "{sv}", "shift_switch", g_variant_new_boolean(false));
        g_variant_builder_add(&builder, "{sv}", "shift_switch", g_variant_new_boolean(true)); reject(bus, builder);
        require(read(path) == before && query_native_input().preferences == preferences, "invalid update partially changed preferences");
        std::cout << "PASS typed validation and atomic rejection of invalid updates\n";

        patch = {}; patch.page_size = 5; patch.shift_switch = false; patch.light = false; patch.fuzzy_pinyin = true;
        require(set_native_input_preferences(patch, error), "cannot save restart preferences");
        const auto expected = query_native_input().preferences;
        auto stopped = service.stop();
        require(WIFEXITED(stopped) && WEXITSTATUS(stopped) == 0, "input service did not stop cleanly");
        absent();
        cli({"status"}, 1);
        service.start(argv[1], argv[2], personal);
        require(query_native_input().preferences == expected, "preferences did not survive service restart");
        struct stat info{}; require(stat(path.c_str(), &info) == 0 && !(info.st_mode & 0077), "input preferences are not private");
        const auto backup = path.string() + ".saved";
        std::filesystem::rename(path, backup); std::filesystem::create_directory(path);
        patch = {}; patch.page_size = 9;
        require(!set_native_input_preferences(patch, error), "failed preference write was reported as successful");
        require(query_native_input().preferences == expected, "failed save changed effective preferences");
        std::filesystem::remove(path); std::filesystem::rename(backup, path);
        request(socket, "clear"); pump(injector, 30);
        injector.type("shurufa"); injector.tap(KEY_SPACE);
        expect(injector, socket, "text", "输入法", "input did not recover after failed configuration save");
        std::cout << "PASS persisted preferences, private file mode and failed-save recovery\n";
        request(socket, "quit");
        const auto app_status = application.stop(0); stopped = service.stop();
        require(WIFEXITED(app_status) && WEXITSTATUS(app_status) == 0 && WIFEXITED(stopped) && WEXITSTATUS(stopped) == 0,
            "control test processes did not exit cleanly");
        absent();
        std::cout << "Native input control integration tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
