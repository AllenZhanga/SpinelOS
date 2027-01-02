#include "test_harness.hpp"
#include "desktop_icon_layout.hpp"

// Stubs for native_shell / main entrypoints not exercised headlessly
void init_native_shell(GtkApplication *, AppState *) {}
void shutdown_native_shell(AppState *) {}
void native_shell_sync_telemetry(AppState *) {}
void native_shell_sync_windows(AppState *) {}
void native_shell_sync_desktop(AppState *) {}
void native_shell_sync_wallpaper(AppState *) {}
void native_shell_sync_theme(AppState *) {}
void native_shell_sync_dock(AppState *) {}
void native_shell_sync_clock(AppState *) {}
void native_shell_sync_perf(AppState *) {}
void native_shell_toggle_cc(AppState *) {}
void native_shell_set_cc_visible(AppState *, bool) {}
void native_shell_toggle_launcher(AppState *) {}
void native_shell_toggle_clipboard(AppState *) {}
void native_shell_sync_media_player(AppState *) {}
void native_shell_open_launcher_with_prefix(AppState *, const std::string &) {}
void native_shell_open_quick_ai(AppState *) {}
void native_shell_sync_sandbox(AppState *, const std::string &) {}
void native_shell_show_osd(AppState *, const std::string &, int, bool) {}
void handle_shell_command(AppState *, const std::string &) {}

namespace spinel_test {

int g_failures = 0;

namespace {

struct TempHomeGuard {
    std::string old_home;
    bool had_home = false;
    std::string old_data_home;
    bool had_data_home = false;
    std::string old_config_home;
    bool had_config_home = false;
    std::string old_cache_home;
    bool had_cache_home = false;
    std::string old_dbus;
    bool had_dbus = false;
    std::string old_wayland;
    bool had_wayland = false;
    std::string old_display;
    bool had_display = false;
    std::string old_input_backend;
    bool had_input_backend = false;
    std::string old_settings_backend;
    bool had_settings_backend = false;
    fs::path tmp_dir;

    explicit TempHomeGuard(bool preserve_test_bus = false) {
        const char *h = std::getenv("HOME");
        if (h) {
            had_home = true;
            old_home = h;
        }
        if (const char *data_home = std::getenv("XDG_DATA_HOME")) {
            had_data_home = true;
            old_data_home = data_home;
        }
        if (const char *config_home = std::getenv("XDG_CONFIG_HOME")) {
            had_config_home = true;
            old_config_home = config_home;
        }
        if (const char *cache_home = std::getenv("XDG_CACHE_HOME")) {
            had_cache_home = true;
            old_cache_home = cache_home;
        }
        if (const char *dbus = std::getenv("DBUS_SESSION_BUS_ADDRESS")) {
            had_dbus = true;
            old_dbus = dbus;
        }
        if (const char *wl = std::getenv("WAYLAND_DISPLAY")) {
            had_wayland = true;
            old_wayland = wl;
        }
        if (const char *disp = std::getenv("DISPLAY")) {
            had_display = true;
            old_display = disp;
        }
        if (const char *backend = std::getenv("SPINEL_INPUT_BACKEND")) {
            had_input_backend = true; old_input_backend = backend;
        }
        if (const char *backend = std::getenv("GSETTINGS_BACKEND")) {
            had_settings_backend = true; old_settings_backend = backend;
        }
        tmp_dir = fs::temp_directory_path() / ("spinel-test-" + std::to_string(::getpid()));
        std::error_code ec;
        fs::remove_all(tmp_dir, ec);
        fs::create_directories(tmp_dir, ec);
        setenv("HOME", tmp_dir.c_str(), 1);
        setenv("XDG_DATA_HOME", (tmp_dir / "data").c_str(), 1);
        setenv("XDG_CONFIG_HOME", (tmp_dir / "config").c_str(), 1);
        setenv("XDG_CACHE_HOME", (tmp_dir / "cache").c_str(), 1);
        setenv("SPINEL_TEST_ISOLATED", "1", 1);
        // Theme tests must never write to the developer's real desktop settings.
        setenv("GSETTINGS_BACKEND", "memory", 1);
        // An unset address is rediscovered from XDG_RUNTIME_DIR by desktop
        // helpers. Use an explicit disconnected address so unit tests neither
        // discover nor change a developer's real input service.
        if (!preserve_test_bus) setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/dev/null", 1);
        unsetenv("WAYLAND_DISPLAY");
        unsetenv("DISPLAY");
        unsetenv("SPINEL_INPUT_BACKEND");
    }

    ~TempHomeGuard() {
        if (had_home) {
            setenv("HOME", old_home.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
        if (had_data_home) setenv("XDG_DATA_HOME", old_data_home.c_str(), 1);
        else unsetenv("XDG_DATA_HOME");
        if (had_config_home) setenv("XDG_CONFIG_HOME", old_config_home.c_str(), 1);
        else unsetenv("XDG_CONFIG_HOME");
        if (had_cache_home) setenv("XDG_CACHE_HOME", old_cache_home.c_str(), 1);
        else unsetenv("XDG_CACHE_HOME");
        if (had_dbus) setenv("DBUS_SESSION_BUS_ADDRESS", old_dbus.c_str(), 1);
        else unsetenv("DBUS_SESSION_BUS_ADDRESS");
        if (had_wayland) setenv("WAYLAND_DISPLAY", old_wayland.c_str(), 1);
        else unsetenv("WAYLAND_DISPLAY");
        if (had_display) setenv("DISPLAY", old_display.c_str(), 1);
        else unsetenv("DISPLAY");
        if (had_input_backend) setenv("SPINEL_INPUT_BACKEND", old_input_backend.c_str(), 1);
        else unsetenv("SPINEL_INPUT_BACKEND");
        if (had_settings_backend) setenv("GSETTINGS_BACKEND", old_settings_backend.c_str(), 1);
        else unsetenv("GSETTINGS_BACKEND");
        unsetenv("SPINEL_TEST_ISOLATED");
        std::error_code ec;
        fs::remove_all(tmp_dir, ec);
    }
};

void test_desktop_icon_layout() {
    using spinel::desktop::Cell;
    using spinel::desktop::arrange_cells;
    using spinel::desktop::snap_cell;
    EXPECT((snap_cell(-20, -30, 4, 3) == Cell{0, 0}));
    EXPECT((snap_cell(99999, 99999, 4, 3) == Cell{3, 2}));
    EXPECT((snap_cell(120, 240, 4, 3) == Cell{1, 2}));
    EXPECT((snap_cell(200, 200, 0, 0) == Cell{0, 0}));

    auto cells = arrange_cells({std::nullopt, Cell{0, 0}, Cell{2, 1}, Cell{0, 0}}, 3, 2);
    EXPECT((cells[1] == Cell{0, 0}));
    EXPECT((cells[2] == Cell{2, 1}));
    EXPECT((cells[0] == Cell{0, 1}));
    std::set<std::pair<int, int>> occupied;
    for (const auto &cell : cells) EXPECT(occupied.emplace(cell.column, cell.row).second);

    // Smaller displays and overflow retain every icon without overlapping cells.
    cells = arrange_cells({Cell{8, 8}, Cell{9, 9}, std::nullopt, std::nullopt}, 1, 2);
    occupied.clear();
    for (const auto &cell : cells) {
        EXPECT(cell.column == 0 && cell.row >= 0 && cell.row < 4);
        EXPECT(occupied.emplace(cell.column, cell.row).second);
    }
    EXPECT(arrange_cells({}, 0, 0).empty());
}

void test_builtin_wallpaper_ipc() {
    const char *previous = std::getenv("SPINEL_UI_DIR");
    bool had_previous = previous != nullptr;
    std::string old_directory = previous ? previous : "";
    fs::path ui = fs::path(home_dir()) / "test-ui";
    EXPECT(write_text_file((ui / "wallpapers/mist.png").string(), "test-image"));
    setenv("SPINEL_UI_DIR", ui.c_str(), 1);

    AppState state;
    // The voice-key route must recognize credential updates without returning
    // the credential in an IPC reply, even when no input service is present.
    std::string voice_reply;
    EXPECT(dispatch_ipc_command(&state, R"({"id":901,"method":"ime:voice-key-set","params":{"api_key":"voice-test-secret"}})", {}, &voice_reply));
    EXPECT(voice_reply.find("voice-test-secret") == std::string::npos);
    EXPECT(dispatch_ipc_command(&state, "wallpaper:builtin:mist", {}));
    EXPECT(get_custom_wallpaper_image() == (ui / "wallpapers/mist.png").string());
    EXPECT(dispatch_ipc_command(&state, "wallpaper:builtin:../../other", {}));
    EXPECT(get_custom_wallpaper_image() == (ui / "wallpapers/mist.png").string());
    fs::remove(ui / "wallpapers/mist.png");
    EXPECT(!set_builtin_wallpaper(nullptr, "unknown"));

    state.sandbox_shell_mode = true;
    std::string reply;
    EXPECT(!dispatch_ipc_command(&state, R"({"id":900,"method":"wallpaper:builtin:dunes"})", {}, &reply));
    EXPECT(reply.find("sandbox") != std::string::npos);
    set_custom_wallpaper_image(nullptr, "");
    if (had_previous) setenv("SPINEL_UI_DIR", old_directory.c_str(), 1);
    else unsetenv("SPINEL_UI_DIR");
}

}  // namespace

}  // namespace spinel_test

int main(int argc, char **argv) {
    std::string suite = "all";
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--suite" && i + 1 < argc) {
            suite = argv[++i];
        }
    }
    const bool private_input_bus = suite == "sys-native-ime";
    if (private_input_bus) {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR"), *marker = std::getenv("SPINEL_IME_AUTOSTART_MARKER");
        if (!runtime || !marker || !std::string(runtime).starts_with("/tmp/spinel-ime-wayland-") ||
            fs::path(marker) != fs::path(runtime) / "unexpected-input-autostart" || !std::getenv("DBUS_SESSION_BUS_ADDRESS")) {
            std::cerr << "Native control tests require the isolated input harness.\n"; return 2;
        }
    }
    spinel_test::TempHomeGuard guard(private_input_bus);

    if (suite == "all" || suite == "core") {
        AppState defaults_state;
        EXPECT(dispatch_ipc_command(&defaults_state, "settings:default-apps-get", {}));
        EXPECT(dispatch_ipc_command(&defaults_state,
            R"({"method":"settings:default-apps-set","params":{"type":"not-a-role","app":"../invalid.desktop"}})", {}));
        static std::string opened_defaults_tab;
        IpcHostActions defaults_actions;
        defaults_actions.open_settings = +[](AppState *, const std::string &tab) { opened_defaults_tab = tab; };
        EXPECT(dispatch_ipc_command(&defaults_state, "settings:open:default-apps", defaults_actions));
        EXPECT(opened_defaults_tab == "default-apps");
        EXPECT(dispatch_ipc_command(&defaults_state, "settings:background-get", {}));
        EXPECT(dispatch_ipc_command(&defaults_state,
            R"({"method":"settings:background-set","params":{"kind":"service","scope":"system","id":"NetworkManager.service","action":"stop"}})", {}));
        EXPECT(dispatch_ipc_command(&defaults_state, "settings:open:background", defaults_actions));
        EXPECT(opened_defaults_tab == "background");

        static int windows_prompts = 0;
        IpcHostActions power;
        power.confirm_windows = +[](AppState *) { ++windows_prompts; };
        AppState host;
        static int managers = 0;
        power.open_dual_boot = +[](AppState *) { ++managers; };
        EXPECT(dispatch_ipc_command(&host, "settings:dual-boot", power));
        EXPECT(!dispatch_ipc_command(&host, "settings:dual-boot:install", power));
        EXPECT(managers == 1);
        EXPECT(dispatch_ipc_command(&host, "power:windows", power));
        EXPECT(!dispatch_ipc_command(&host, "power:windows:0001", power));
        host.sandbox_shell_mode = true;
        EXPECT(!dispatch_ipc_command(&host, R"({"method":"power:windows"})", power));
        EXPECT(!dispatch_ipc_command(&host, "settings:dual-boot", power));
        EXPECT(managers == 1);
        EXPECT(windows_prompts == 1);

        spinel_test::run_core_tests();
        spinel_test::run_icon_resolver_tests();
        spinel_test::test_builtin_wallpaper_ipc();
        spinel_test::test_desktop_icon_layout();
    }
    if (suite == "all" || suite == "sys") spinel_test::run_sys_tests();
    if (private_input_bus) spinel_test::run_native_ime_controls();
    if (suite == "all" || suite == "ai") spinel_test::run_sandbox_ai_tests();
    if (suite != "all" && suite != "core" && suite != "sys" && suite != "ai" && !private_input_bus) {
        std::cerr << "Unknown test suite: " << suite << "\n";
        return 2;
    }

    wait_all_async_tasks(5000);

    if (spinel_test::g_failures > 0) {
        std::cerr << spinel_test::g_failures << " assertion(s) failed.\n";
        return 1;
    }
    std::cout << "SpinelOS unit tests (" << suite << ") passed.\n";
    return 0;
}
