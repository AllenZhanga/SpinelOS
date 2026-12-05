#include "test_harness.hpp"
#include "files_ops.hpp"
#include "greeter_ipc.hpp"
#include "steam_runtime.hpp"
#include "windows_runtime.hpp"
#include "proxy_routes.hpp"

#include <atomic>
#include <chrono>
#include <thread>

namespace spinel_test {

void run_steam_compat_tests();
void run_background_tests();
void run_store_tests();
void run_app_management_tests();

namespace {

void test_common_utils() {
    EXPECT(trim_copy("  hello \t\r\n") == "hello");
    EXPECT(trim_copy("   ") == "");
    EXPECT(json_escape("a\"b\\c\nd\te") == "a\\\"b\\\\c\\nd\\te");
    EXPECT(json_escape(std::string("x") + '\x05' + "y") == "x y");

    auto lines = split_lines("alpha\r\nbeta\ngamma");
    EXPECT(lines.size() == 3);
    EXPECT(lines[0] == "alpha");
    EXPECT(lines[1] == "beta");
    EXPECT(lines[2] == "gamma");

    fs::path p = fs::path(home_dir()) / "nested/dir/sample.conf";
    EXPECT(write_text_file(p.string(), "first line\nsecond line\n"));
    EXPECT(read_first_line(p.string(), "fallback") == "first line");
    EXPECT(read_first_line((fs::path(home_dir()) / "missing.conf").string(), "fallback") == "fallback");

    // Verify ensure_display_env() recovers DBUS_SESSION_BUS_ADDRESS from $XDG_RUNTIME_DIR/bus even when DISPLAY is set
    const char *old_rt = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved_rt = old_rt ? old_rt : "";
    const bool had_rt = old_rt != nullptr;
    const char *old_dbus = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    const std::string saved_dbus = old_dbus ? old_dbus : "";
    const bool had_dbus = old_dbus != nullptr;
    const char *old_disp = std::getenv("DISPLAY");
    const std::string saved_disp = old_disp ? old_disp : "";
    const bool had_disp = old_disp != nullptr;
    const char *old_xdg = std::getenv("XDG_CURRENT_DESKTOP");
    const std::string saved_xdg = old_xdg ? old_xdg : "";
    const bool had_xdg = old_xdg != nullptr;
    const char *old_gtk_im = std::getenv("GTK_IM_MODULE");
    const std::string saved_gtk_im = old_gtk_im ? old_gtk_im : "";
    const bool had_gtk_im = old_gtk_im != nullptr;
    const char *old_xmodifiers = std::getenv("XMODIFIERS");
    const std::string saved_xmodifiers = old_xmodifiers ? old_xmodifiers : "";
    const bool had_xmodifiers = old_xmodifiers != nullptr;

    fs::path bus_sock = fs::path(home_dir()) / "bus";
    int sock_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    EXPECT(sock_fd >= 0);
    if (sock_fd >= 0) {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", bus_sock.c_str());
        EXPECT(::bind(sock_fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0);

        setenv("XDG_RUNTIME_DIR", home_dir().c_str(), 1);
        unsetenv("DBUS_SESSION_BUS_ADDRESS");
        setenv("DISPLAY", ":99", 1);
        unsetenv("XDG_CURRENT_DESKTOP");
        setenv("GTK_IM_MODULE", "wayland", 1);

        ensure_display_env();

        const char *got_dbus = std::getenv("DBUS_SESSION_BUS_ADDRESS");
        EXPECT(got_dbus != nullptr && std::string(got_dbus) == ("unix:path=" + bus_sock.string()));
        const char *got_xdg = std::getenv("XDG_CURRENT_DESKTOP");
        EXPECT(got_xdg != nullptr && std::string(got_xdg).find("GNOME") != std::string::npos);
        EXPECT(std::getenv("GTK_IM_MODULE") == nullptr);
        setenv("GTK_IM_MODULE", "fcitx", 1);
        setenv("XMODIFIERS", "@im=fcitx", 1);
        ensure_display_env();
        EXPECT(std::getenv("GTK_IM_MODULE") == nullptr);
        const char *got_xmod = std::getenv("XMODIFIERS");
        EXPECT(got_xmod != nullptr && std::string(got_xmod) == "@im=spinel");

        ::close(sock_fd);
    }

    if (had_rt) setenv("XDG_RUNTIME_DIR", saved_rt.c_str(), 1); else unsetenv("XDG_RUNTIME_DIR");
    if (had_dbus) setenv("DBUS_SESSION_BUS_ADDRESS", saved_dbus.c_str(), 1); else unsetenv("DBUS_SESSION_BUS_ADDRESS");
    if (had_disp) setenv("DISPLAY", saved_disp.c_str(), 1); else unsetenv("DISPLAY");
    if (had_xdg) setenv("XDG_CURRENT_DESKTOP", saved_xdg.c_str(), 1); else unsetenv("XDG_CURRENT_DESKTOP");
    if (had_gtk_im) setenv("GTK_IM_MODULE", saved_gtk_im.c_str(), 1); else unsetenv("GTK_IM_MODULE");
    if (had_xmodifiers) setenv("XMODIFIERS", saved_xmodifiers.c_str(), 1); else unsetenv("XMODIFIERS");
}

void test_wine_launch() {
    const fs::path base = fs::path(home_dir()) / "wine-test";
    const fs::path program = base / "应用 1 & setup.ExE";
    const fs::path runner = base / "bin" / "wine";
    const fs::path font_matcher = base / "bin" / "fc-match";
    const fs::path args_file = base / "launch.args";
    const fs::path prefix = spinel_wine_prefix();
    const fs::path registry = prefix / "mock-registry";
    EXPECT(write_text_file(program.string(), "Windows program placeholder"));
    EXPECT(write_text_file((registry / "SimSun").string(), "User-picked font\n"));
    EXPECT(write_text_file(font_matcher.string(), "#!/bin/sh\nprintf '%s' 'Noto Sans CJK SC'\n"));
    EXPECT(write_text_file(runner.string(),
                           "#!/bin/sh\n"
                           "test -d \"$(dirname -- \"$WINEPREFIX\")\" || exit 1\n"
                           "if [ \"$1\" = 'C:\\windows\\system32\\reg.exe' ]; then\n"
                           "  test ! -f \"$WINEPREFIX/fail-proxy\" || exit 1\n"
                           "  value=\"$WINEPREFIX/mock-registry/$5\"\n"
                           "  case \"$2\" in\n"
                           "    query) test -f \"$value\";;\n"
                           "    add) printf '%s\\n' \"$9\" > \"$value\"; printf '%s\\n' \"$5\" >> \"$WINEPREFIX/proxy.calls\";;\n"
                           "  esac\n"
                           "  exit $?\n"
                           "fi\n"
                           "printf '%s\\n' \"${http_proxy-}\" \"${SPINEL_WINE_PROXY_ENABLED-}\" > \"$WINEPREFIX/launch.proxy\"\n"
                           "printf '%s\\n' \"$#\" \"$1\" \"$PWD\" \"$WINEPREFIX\" > launch.args\n"));
    const fs::path managed = fs::path(g_get_user_data_dir()) / "spinelos/windows/runners/umu/test";
    EXPECT(write_text_file((managed / "proton").string(), "#!/bin/sh\nexec '" + runner.string() + "' \"$@\"\n"));
    fs::permissions(managed / "proton", fs::perms::owner_exec, fs::perm_options::add);
    EXPECT(write_text_file((managed / "toolmanifest.vdf").string(), "managed test runtime"));
    EXPECT(write_text_file((managed / ".spinel-install.json").string(), "{\"engine\":\"umu\",\"version\":\"test\"}"));
    EXPECT(write_text_file((managed.parent_path() / "current.json").string(), "{\"version\":\"test\"}"));
    const fs::path umu = base / "bin/umu-run";
    EXPECT(write_text_file(umu.string(), R"mock(#!/usr/bin/python3
import json,os,re,sys
from pathlib import Path
p=Path(os.environ['WINEPREFIX'])
(p/'selected-runtime').write_text(os.environ['PROTONPATH'])
if sys.argv[1:3] == ['regedit','/S']:
    if (p/'fail-proxy').exists():sys.exit(1)
    for line in Path(sys.argv[3]).read_text(encoding='utf-16').splitlines():
        match=re.match(r'^"([^"]+)"=(.*)$',line)
        if not match or match[2]=='-':continue
        name,value=match.groups()
        if value.startswith('dword:'):value=str(int(value[6:],16))
        elif value.startswith('hex:'):value=value[4:].replace(',','')
        else:value=json.loads(value)
        (p/'mock-registry'/name).write_text(value+'\n')
        with (p/'proxy.calls').open('a') as output:output.write(name+'\n')
    sys.exit(0)
os.execv(os.environ['PROTONPATH']+'/proton',[os.environ['PROTONPATH']+'/proton',*sys.argv[1:]])
)mock"));
    EXPECT(write_text_file((prefix / "user.reg").string(),
        "WINE REGISTRY Version 2\n[Software\\\\Wine\\\\Fonts\\\\Replacements]\n\"SimSun\"=\"User-picked font\"\n"));
    fs::permissions(umu, fs::perms::owner_exec, fs::perm_options::add);
    g_autofree char *identity = g_compute_checksum_for_string(G_CHECKSUM_SHA256, fs::canonical(program).c_str(), -1);
    EXPECT(write_text_file((fs::path(g_get_user_config_dir()) / "spinelos/windows-apps" / (std::string(identity) + ".json")).string(),
        "{\"id\":\"" + std::string(identity) + "\",\"name\":\"Installer\",\"target\":\"" + program.string() + "\",\"prefix\":\"" + prefix.string() + "\",\"engine\":\"umu\",\"version\":\"test\"}"));
    EXPECT(write_text_file((prefix / ".spinel-runtime-ready.json").string(), "{\"engine\":\"umu\",\"version\":\"test\"}"));
    fs::permissions(runner, fs::perms::owner_exec, fs::perm_options::add);
    fs::permissions(font_matcher, fs::perms::owner_exec, fs::perm_options::add);
    fs::create_directory(base / "directory.exe");
    EXPECT(is_windows_executable(program));
    EXPECT(!is_windows_executable(base / "missing.exe"));
    EXPECT(!is_windows_executable(base / "directory.exe"));
    EXPECT(!is_windows_executable(runner));

    const char *path_env = std::getenv("PATH");
    const bool had_path = path_env != nullptr;
    const std::string original_path = had_path ? path_env : "";
    setenv("PATH", (runner.parent_path().string() + ":" SPINEL_TEST_WINE_HELPER_DIR ":/usr/bin").c_str(), 1);
    g_autoptr(GError) spawn_error = nullptr;
    g_autoptr(GSubprocess) process = launch_windows_executable(program, &spawn_error);
    if (had_path) setenv("PATH", original_path.c_str(), 1);
    else unsetenv("PATH");
    EXPECT(process != nullptr);
    if (!process) return;
    EXPECT(g_subprocess_wait_check(process, nullptr, nullptr));

    const fs::path canonical_program = fs::canonical(program);
    const fs::path working_dir = canonical_program.parent_path();
    std::ifstream args(args_file);
    std::vector<std::string> actual;
    for (std::string line; std::getline(args, line);) actual.push_back(std::move(line));
    const std::vector<std::string> expected = {
        "1", canonical_program.string(), working_dir.string(), prefix.string()
    };
    EXPECT(actual == expected);
    EXPECT(read_first_line((registry / "SimSun").string(), "") == "User-picked font");
    EXPECT(read_first_line((registry / "NSimSun").string(), "") == "Noto Sans CJK SC");
    EXPECT(read_first_line((registry / "Microsoft YaHei UI").string(), "") == "Noto Sans CJK SC");
    EXPECT(fs::is_regular_file(prefix / ".spinelos-cjk-fonts-v1"));
    EXPECT(read_first_line((registry / "ProxyEnable").string()) == "0");

    fs::path proxy_config = fs::path(home_dir()) / ".config/spinelos/proxy.conf";
    EXPECT(write_text_file(proxy_config.string(), "enabled=true\nhttp_proxy=http://127.0.0.1:17897\nno_proxy=localhost,192.168.0.0/16\n"));
    setenv("PATH", (runner.parent_path().string() + ":" SPINEL_TEST_WINE_HELPER_DIR ":/usr/bin").c_str(), 1);
    auto launch_and_wait = [&]() {
        g_autoptr(GSubprocess) child = launch_windows_executable(program, nullptr);
        EXPECT(child != nullptr);
        if (child) EXPECT(g_subprocess_wait_check(child, nullptr, nullptr));
    };
    launch_and_wait();
    EXPECT(read_first_line((registry / "ProxyEnable").string()) == "1");
    EXPECT(read_first_line((registry / "ProxyServer").string()) == "http=127.0.0.1:17897;https=127.0.0.1:17897");
    EXPECT(read_first_line((registry / "ProxyOverride").string()) == "localhost;192.168.*.*");
    EXPECT(read_first_line((prefix / "launch.proxy").string()) == "http://127.0.0.1:17897");
    auto calls = fs::file_size(prefix / "proxy.calls");
    launch_and_wait();
    EXPECT(fs::file_size(prefix / "proxy.calls") == calls);
    EXPECT(write_text_file(proxy_config.string(), "enabled=true\nhttp_proxy=http://127.0.0.1:17898\n"));
    launch_and_wait();
    EXPECT(read_first_line((registry / "ProxyServer").string()).find(":17898") != std::string::npos);
    EXPECT(write_text_file(proxy_config.string(), "enabled=false\n"));
    launch_and_wait();
    EXPECT(read_first_line((registry / "ProxyEnable").string()) == "0");
    EXPECT(read_first_line((registry / "ProxyServer").string()).empty());
    EXPECT(read_first_line((registry / "WinHttpSettings").string()) == "1800000000000000010000000000000000000000");
    EXPECT(read_first_line((prefix / "launch.proxy").string()).empty());

    // A late background refresh cannot overwrite a newer snapshot; registry
    // failures must leave the cache untouched so the next launch retries.
    auto snapshot = wine_proxy_environment({{"http_proxy", "http://127.0.0.1:17899"}});
    auto sync_snapshot = [&](const std::string &generation) {
        g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
            static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
        g_subprocess_launcher_setenv(launcher, "WINEPREFIX", prefix.c_str(), TRUE);
        for (const auto &[key, value] : snapshot) g_subprocess_launcher_setenv(launcher, key.c_str(), value.c_str(), TRUE);
        g_subprocess_launcher_setenv(launcher, "SPINEL_WINE_PROXY_BOOT", "unit-test-boot", TRUE);
        g_subprocess_launcher_setenv(launcher, "SPINEL_WINE_PROXY_GENERATION", generation.c_str(), TRUE);
        const char *argv[] = {SPINEL_TEST_WINE_HELPER_DIR "/spinel-wine", runner.c_str(), "--spinel-sync-proxy", nullptr};
        g_autoptr(GSubprocess) child = g_subprocess_launcher_spawnv(launcher, argv, nullptr);
        EXPECT(child != nullptr);
        return child && g_subprocess_wait_check(child, nullptr, nullptr);
    };
    EXPECT(write_text_file((prefix / "fail-proxy").string(), "fail"));
    EXPECT(!sync_snapshot("2"));
    fs::remove(prefix / "fail-proxy");
    EXPECT(sync_snapshot("2"));
    EXPECT(read_first_line((registry / "ProxyServer").string()).find(":17899") != std::string::npos);
    calls = fs::file_size(prefix / "proxy.calls");
    snapshot = wine_proxy_environment({});
    EXPECT(sync_snapshot("1"));
    EXPECT(fs::file_size(prefix / "proxy.calls") == calls);
    EXPECT(read_first_line((registry / "ProxyEnable").string()) == "1");
    EXPECT(sync_snapshot("3"));
    EXPECT(read_first_line((registry / "ProxyEnable").string()) == "0");
    fs::remove(proxy_config);
    if (had_path) setenv("PATH", original_path.c_str(), 1);
    else unsetenv("PATH");
}

void test_shared_proton_discovery() {
    const fs::path base = fs::path(home_dir()) / "proton-discovery";
    const fs::path steam = base / ".local/share/Steam";
    const fs::path library = base / "外置盘 Game Library";
    const fs::path common = library / "steamapps/common";
    auto executable = [](const fs::path &path) {
        EXPECT(write_text_file(path.string(), "#!/bin/sh\nexit 0\n"));
        fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
    };
    EXPECT(write_text_file((steam / "steamapps/libraryfolders.vdf").string(),
        "\"libraryfolders\"\n{\n\"1\"\n{\n\"path\" \"" + library.string() + "\"\n}\n}\n"));
    EXPECT(write_text_file((library / "steamapps/appmanifest_4183110.acf").string(),
        "\"AppState\"\n{\n\"installdir\" \"SteamLinuxRuntime_4\"\n}\n"));
    const fs::path runtime = common / "SteamLinuxRuntime_4/_v2-entry-point";
    executable(runtime);
    const fs::path official = common / "Proton - Experimental";
    executable(official / "proton");
    EXPECT(write_text_file((official / "toolmanifest.vdf").string(),
        "\"manifest\"\n{\n\"require_tool_appid\" \"4183110\"\n}\n"));
    auto config = [&](const std::string &name) {
        EXPECT(write_text_file((steam / "config/config.vdf").string(),
            "\"CompatToolMapping\"\n{\n\"123\"\n{\n\"name\" \"other\"\n}\n\"0\"\n{\n\"name\" \"" + name + "\"\n}\n}\n"));
    };
    config("proton_experimental");
    auto found = spinel::steam::find_proton_runtime(base.string());
    EXPECT(found && found->proton == official / "proton" && found->runtime_entry == runtime);
    const fs::path shared = base / "shared-runner";
    executable(shared / "proton");
    EXPECT(write_text_file((shared / "toolmanifest.vdf").string(),
        "\"require_tool_appid\" \"4183110\"\n"));
    const fs::path registered = steam / "compatibilitytools.d/renamed-tool-directory";
    EXPECT(write_text_file((shared / "compatibilitytool.vdf").string(),
        "\"compatibilitytools\" { \"compat_tools\" { \"test-dwproton\" { \"install_path\" \".\" } } }\n"));
    fs::create_directories(registered.parent_path());
    fs::create_directory_symlink(shared, registered);
    config("test-dwproton");
    found = spinel::steam::find_proton_runtime(base.string());
    EXPECT(found && fs::canonical(found->proton) == shared / "proton");
    // A disconnected library must not leave an apparently usable runtime.
    fs::rename(library, base / "unmounted");
    EXPECT(!spinel::steam::find_proton_runtime(base.string()));
    fs::rename(base / "unmounted", library);
    EXPECT(write_text_file((library / "steamapps/appmanifest_4183110.acf").string(),
        "\"installdir\" \"../../outside\"\n"));
    EXPECT(!spinel::steam::find_proton_runtime(base.string()));
    fs::remove_all(base);
}

void test_shared_proton_launch() {
    const fs::path base = fs::path(home_dir()) / "wine-test";
    const fs::path program = base / "应用 1 & setup.ExE";
    const fs::path prefix = spinel_wine_prefix();
    const fs::path steam = fs::path(home_dir()) / ".local/share/Steam";
    EXPECT(write_text_file((steam / "config/config.vdf").string(), "Steam settings must remain unchanged\n"));
    const std::string original_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", (base.string() + "/bin:" SPINEL_TEST_WINE_HELPER_DIR ":/usr/bin").c_str(), 1);
    WindowsRuntimeProfile profile;
    EXPECT(windows_runtime_profile(program, profile));
    EXPECT(profile.engine == "umu" && profile.ready);
    g_autoptr(GSubprocess) child = launch_windows_executable(program, nullptr);
    EXPECT(child && g_subprocess_wait_check(child, nullptr, nullptr));
    EXPECT(read_first_line((prefix / "selected-runtime").string()).find("runners/umu/test") != std::string::npos);
    EXPECT(read_first_line((steam / "config/config.vdf").string()) == "Steam settings must remain unchanged");
    // A second, unconfigured application gets an independent environment and
    // asks for preparation instead of silently reusing Wine or Steam Proton.
    const fs::path second = base / "downloaded-game.exe";
    EXPECT(write_text_file(second.string(), "test executable"));
    EXPECT(windows_runtime_profile(second, profile));
    EXPECT(profile.engine == "umu" && !profile.ready && profile.prefix != prefix);
    g_autoptr(GError) error = nullptr;
    g_autoptr(GSubprocess) missing = launch_windows_executable(second, &error);
    EXPECT(!missing && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED));
    setenv("PATH", original_path.c_str(), 1);
    fs::remove_all(steam);
}

void test_wine_proxy_fields() {
    auto field = [](const auto &values, const std::string &key) {
        for (const auto &item : values) if (item.first == key) return item.second;
        return std::string{};
    };
    auto values = wine_proxy_environment({{"http_proxy", "http://[::1]:7897"},
        {"all_proxy", "socks5h://127.0.0.1:1080"}, {"no_proxy", "localhost,192.168.0.0/16,10.0.0.0/8,.local,192.0.2.0/25"}});
    EXPECT(field(values, "SPINEL_WINE_PROXY_SERVER") == "http=[::1]:7897;https=[::1]:7897;socks=127.0.0.1:1080");
    EXPECT(field(values, "SPINEL_WINE_PROXY_BYPASS") == "localhost;192.168.*.*;10.*.*.*;*.local");
    EXPECT(field(values, "SPINEL_WINE_PROXY_WININET").rfind("460000000000000003000000", 0) == 0);
    EXPECT(field(values, "SPINEL_WINE_PROXY_WINHTTP").rfind("180000000000000002000000", 0) == 0);
    values = wine_proxy_environment({});
    EXPECT(field(values, "SPINEL_WINE_PROXY_ENABLED") == "0");
    EXPECT(field(values, "SPINEL_WINE_PROXY_WINHTTP") == "1800000000000000010000000000000000000000");
    values = wine_proxy_environment({{"http_proxy", "http://user:password@proxy.example:80"}});
    EXPECT(field(values, "SPINEL_WINE_PROXY_ENABLED") == "0");
}

void test_proxy_routes() {
    using namespace spinel::network;
    EXPECT(fake_ip_prefix("198.18.0.154") == "198.18.0.0/16");
    EXPECT(fake_ip_prefix("198.19.255.254") == "198.19.0.0/16");
    EXPECT(fake_ip_prefix("198.20.0.1").empty());
    EXPECT(!valid_proxy_interface("Meta;touch bad"));
    const std::vector<ProxyTunnel> tunnels{{"Meta", "198.18.0.1"}};
    auto plan = plan_fake_ip_routes(tunnels, {});
    EXPECT(plan.size() == 1 && plan[0][1] == "add" && plan[0][2] == "198.18.0.0/16");
    const ProxyRoute owned{"198.18.0.0/16", "Meta", "242", fake_ip_route_metric};
    EXPECT(plan_fake_ip_routes(tunnels, {owned}).empty());
    plan = plan_fake_ip_routes({}, {owned, {"0.0.0.0/0", "eno1", "static", 100}});
    EXPECT(plan.size() == 1 && plan[0][1] == "del");
    EXPECT(plan_fake_ip_routes({{"vpn0", "10.0.0.1"}}, {}).empty());
    EXPECT(plan_fake_ip_routes({{"Meta", "198.18.0.1"}, {"Other", "198.18.0.5"}}, {}).empty());
    EXPECT(plan_fake_ip_routes(tunnels, {{"198.18.0.0/16", "Meta", "static", 42}}).empty());
    plan = plan_fake_ip_routes({{"NewTun", "198.18.0.1"}}, {owned});
    EXPECT(plan.size() == 2 && plan[0][1] == "del" && plan[1][1] == "add");
}

void test_input_defaults() {
    ensure_input_defaults(true);
    ensure_input_defaults(true);
    EXPECT(!fs::exists(fs::path(g_get_user_config_dir()) / "fcitx5"));
    std::ifstream flags(fs::path(home_dir()) / ".config/chromium-flags.conf");
    const std::string text{std::istreambuf_iterator<char>(flags), {}};
    EXPECT(text.find("--enable-wayland-ime") != std::string::npos);
}

void test_file_associations() {
    const fs::path base = fs::path(home_dir()) / "associated-files";
    EXPECT(write_text_file((base / "notes.txt").string(), "a plain text document\n"));
    EXPECT(write_text_file((base / "second.txt").string(), "another document\n"));
    EXPECT(write_text_file((base / "document.PDF").string(), "%PDF-1.4\n"));
    EXPECT(write_text_file((base / "Application.EXE").string(), "fixture with an uppercase extension\n"));
    for (const char *name : {"Launch.BAT", "Launch.cMd", "Setup.MSI", "Game.LNK"})
        EXPECT(write_text_file((base / name).string(), "fixture for a Windows shell file\n"));
    EXPECT(write_text_file((base / "app.DEB").string(), "deb package fixture\n"));
    EXPECT(write_text_file((base / "tool.rpm").string(), "rpm package fixture\n"));
    fs::create_directories(base / "dir.deb");
    auto query = [&](const char *name) {
        g_autoptr(GFile) file = g_file_new_for_path((base / name).c_str());
        return query_file_open_type(file, nullptr);
    };
    const auto text = query("notes.txt");
    const auto pdf = query("document.PDF");
    const auto exe = query("Application.EXE");
    const auto deb = query("app.DEB");
    const auto rpm = query("tool.rpm");
    EXPECT(text && text->content_type == "text/plain" && !text->windows_exe && !text->linux_pkg && text->can_set_default());
    EXPECT(pdf && pdf->content_type == "application/pdf" && !pdf->windows_exe && !pdf->linux_pkg);
    EXPECT(exe && exe->content_type == "application/vnd.microsoft.portable-executable" && exe->windows_exe && !exe->linux_pkg);
    for (const auto &[name, mime] : std::vector<std::pair<const char *, const char *>>{
             {"Launch.BAT", "application/x-bat"}, {"Launch.cMd", "application/x-bat"},
             {"Setup.MSI", "application/x-msi"}, {"Game.LNK", "application/x-ms-shortcut"}}) {
        const auto shell_file = query(name);
        EXPECT(is_windows_executable(base / name));
        EXPECT(shell_file && shell_file->windows_exe && shell_file->content_type == mime && shell_file->can_set_default());
    }
    EXPECT(deb && deb->content_type == "application/vnd.debian.binary-package" && deb->linux_pkg && !deb->windows_exe);
    EXPECT(rpm && rpm->content_type == "application/x-rpm" && rpm->linux_pkg && !rpm->windows_exe);
    EXPECT(detect_linux_package_kind(base / "app.DEB") == LinuxPackageKind::Deb);
    EXPECT(detect_linux_package_kind(base / "tool.rpm") == LinuxPackageKind::Rpm);
    EXPECT(detect_linux_package_kind(base / "dir.deb") == LinuxPackageKind::None);
    EXPECT(!is_linux_package_file(base / "notes.txt"));
    EXPECT(!query("."));
    if (!text) return;

    const fs::path apps_dir = fs::path(g_get_user_data_dir()) / "applications";
    EXPECT(write_text_file((apps_dir / "spinel-test-editor.desktop").string(),
        "[Desktop Entry]\nType=Application\nName=Test editor\nExec=/usr/bin/true %f\nMimeType=text/plain;\n"));
    g_autoptr(GAppInfo) editor = nullptr;
    GList *apps = g_app_info_get_all();
    for (auto *entry = apps; entry; entry = entry->next) {
        auto *candidate = G_APP_INFO(entry->data);
        if (g_strcmp0(g_app_info_get_id(candidate), "spinel-test-editor.desktop") == 0) {
            editor = G_APP_INFO(g_object_ref(candidate));
            break;
        }
    }
    g_list_free_full(apps, g_object_unref);
    EXPECT(editor != nullptr);
    if (!editor) return;
    EXPECT(text->set_default(editor, nullptr));
    const auto second = query("second.txt");
    EXPECT(second && second->content_type == text->content_type);
    g_autoptr(GAppInfo) default_editor = g_app_info_get_default_for_type(text->content_type.c_str(), false);
    EXPECT(default_editor && g_app_info_equal(default_editor, editor));
}

void test_trash_restore() {
    const fs::path base = fs::path(home_dir()) / "restore-test";
    const fs::path source = base / "trash" / "report.txt";
    const fs::path original = base / "documents" / "report.txt";
    EXPECT(write_text_file(source.string(), "trashed content"));
    EXPECT(write_text_file(original.string(), "existing content"));
    const fs::path dangling_link = original.parent_path() / "report (恢复 2).txt";
    fs::create_symlink("missing.txt", dangling_link);

    std::string error;
    fs::path target = original;
    EXPECT(restore_trashed_path(source, target, error));
    EXPECT(target == original.parent_path() / "report (恢复 3).txt");
    EXPECT(read_first_line(target.string()) == "trashed content");
    EXPECT(read_first_line(original.string()) == "existing content");
    EXPECT(fs::is_symlink(dangling_link));
    EXPECT(!fs::exists(source));

    EXPECT(write_text_file(source.string(), "next trashed content"));
    for (int i = 4; i < 100; ++i) {
        fs::path occupied = original.parent_path() / ("report (恢复 " + std::to_string(i) + ").txt");
        EXPECT(write_text_file(occupied.string(), "occupied"));
    }
    target = original;
    EXPECT(!restore_trashed_path(source, target, error));
    EXPECT(!error.empty());
    EXPECT(read_first_line(source.string()) == "next trashed content");
    EXPECT(read_first_line(original.string()) == "existing content");
    EXPECT(read_first_line((original.parent_path() / "report (恢复 99).txt").string()) == "occupied");

    const fs::path source_dir = base / "trash" / "my.dir";
    const fs::path original_dir = base / "documents" / "my.dir";
    EXPECT(write_text_file((source_dir / "payload").string(), "trashed directory content"));
    EXPECT(write_text_file((original_dir / "payload").string(), "existing directory content"));
    target = original_dir;
    EXPECT(restore_trashed_path(source_dir, target, error));
    EXPECT(target == original_dir.parent_path() / "my.dir (恢复 2)");
    EXPECT(read_first_line((target / "payload").string()) == "trashed directory content");
    EXPECT(read_first_line((original_dir / "payload").string()) == "existing directory content");
    EXPECT(!fs::exists(source_dir));
}

void test_theme_and_wallpaper() {
    const fs::path gtk3 = fs::path(std::getenv("XDG_CONFIG_HOME")) / "gtk-3.0";
    const fs::path gtk4 = gtk3.parent_path() / "gtk-4.0";
    const std::string user_rules = "/* User rules remain last. */\nbutton { padding: 7px; }\n";
    EXPECT(write_text_file((gtk3 / "gtk.css").string(), user_rules));
    auto contents = [](const fs::path &path) {
        std::ifstream input(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    g_autoptr(GSettingsSchema) schema = g_settings_schema_source_lookup(
        g_settings_schema_source_get_default(), "org.gnome.desktop.wm.preferences", TRUE);
    EXPECT(schema != nullptr);
    if (schema) {
        g_autoptr(GSettings) settings = g_settings_new_full(schema, nullptr, nullptr);
        EXPECT(g_settings_set_string(settings, "button-layout", "appmenu:close"));
        sync_labwc_window_theme(true);
        g_autofree char *light_layout = g_settings_get_string(settings, "button-layout");
        EXPECT(g_strcmp0(light_layout, ":minimize,maximize,close") == 0);
        // Migrate the previous leading layout that collided with Electron menus.
        EXPECT(g_settings_set_string(settings, "button-layout", "close,minimize,maximize:"));
        sync_labwc_window_theme(false);
        g_autofree char *dark_layout = g_settings_get_string(settings, "button-layout");
        EXPECT(g_strcmp0(dark_layout, ":minimize,maximize,close") == 0);
    }
    const std::string import = "@import url(\"spinel-window-controls.css\");\n";
    EXPECT(contents(gtk3 / "gtk.css") == import + user_rules);
    EXPECT(contents(gtk3 / "gtk.css.before-spinel") == user_rules);
    EXPECT(contents(gtk4 / "gtk.css") == import);
    const auto css_time = fs::last_write_time(gtk3 / "gtk.css");
    sync_labwc_window_theme(true);
    EXPECT(contents(gtk3 / "gtk.css") == import + user_rules);
    EXPECT(fs::last_write_time(gtk3 / "gtk.css") == css_time);
    bool invalid_css = false;
    g_autoptr(GtkCssProvider) provider = gtk_css_provider_new();
    g_signal_connect(provider, "parsing-error", G_CALLBACK(+[](GtkCssProvider *, GtkCssSection *,
                                                           GError *, gpointer invalid) {
        *static_cast<bool *>(invalid) = true;
    }), &invalid_css);
    gtk_css_provider_load_from_path(provider, (gtk4 / "gtk.css").c_str());
    EXPECT(!invalid_css);

    // Respect external theme managers instead of replacing their symlinks.
    const fs::path external = gtk4.parent_path() / "external-theme.css";
    EXPECT(write_text_file(external.string(), user_rules));
    fs::remove(gtk4 / "gtk.css");
    fs::create_symlink(external, gtk4 / "gtk.css");
    sync_labwc_window_theme(false);
    EXPECT(fs::is_symlink(gtk4 / "gtk.css"));
    EXPECT(contents(external) == user_rules);

    auto themes = list_available_themes();
    EXPECT(themes.size() >= 4);
    EXPECT(get_active_theme_id() == "tahoe-light");
    EXPECT(get_active_theme().is_light == true);

    set_active_theme(nullptr, "obsidian-neon");
    EXPECT(get_active_theme_id() == "obsidian-neon");
    EXPECT(get_active_theme().is_light == false);
    EXPECT(get_active_theme().wp_c0 == 0x070510);

    // Custom .theme file parsing
    fs::path custom_theme = fs::path(home_dir()) / ".config/spinelos/themes/midnight-test.theme";
    EXPECT(write_text_file(custom_theme.string(),
                           "name=Midnight Test\n"
                           "subtitle=Unit Test Theme\n"
                           "is_light=false\n"
                           "wp_c0=#112233\n"
                           "wp_glow1=#445566\n"));
    auto with_custom = list_available_themes();
    bool found_custom = false;
    for (const auto &t : with_custom) {
        if (t.id == "midnight-test") {
            found_custom = true;
            EXPECT(t.name == "Midnight Test");
            EXPECT(t.wp_c0 == 0x112233);
            EXPECT(t.wp_glow1 == 0x445566);
        }
    }
    EXPECT(found_custom);

    // Custom wallpaper image persistence + missing file guard
    EXPECT(get_custom_wallpaper_image().empty());
    fs::path fake_img = fs::path(home_dir()) / "Pictures/spinel-demo-wallpaper.jpg";
    EXPECT(write_text_file(fake_img.string(), "fake-jpg-bytes"));
    set_custom_wallpaper_image(nullptr, fake_img.string());
    EXPECT(get_custom_wallpaper_image() == fake_img.string());
    fs::remove(fake_img);
    EXPECT(get_custom_wallpaper_image().empty());
    set_custom_wallpaper_image(nullptr, "");
    EXPECT(get_custom_wallpaper_image().empty());
}

void test_desktop_apps() {
    fs::path app_dir = fs::path(home_dir()) / ".local/share/applications";
    fs::create_directories(app_dir);

    EXPECT(write_text_file((app_dir / "spinel-demo-app.desktop").string(),
                           "[Desktop Entry]\n"
                           "Type=Application\n"
                           "Name=Demo App\n"
                           "Name[zh_CN]=示例应用\n"
                           "Exec=demo-bin %U\n"
                           "Categories=Game;Utility;\n"));
    EXPECT(write_text_file((app_dir / "spinel-hidden-app.desktop").string(),
                           "[Desktop Entry]\n"
                           "Type=Application\n"
                           "Name=Hidden App\n"
                           "NoDisplay=true\n"
                           "Exec=hidden-bin\n"));

    auto apps = list_desktop_apps();
    bool saw_demo = false;
    bool saw_hidden = false;
    for (const auto &a : apps) {
        if (a.id == "spinel-demo-app") {
            saw_demo = true;
            EXPECT(a.name == "示例应用");
            EXPECT(a.category == "Game;Utility;");
        }
        if (a.id == "spinel-hidden-app") {
            saw_hidden = true;
        }
    }
    EXPECT(saw_demo);
    EXPECT(!saw_hidden);

    EXPECT(write_text_file((app_dir / "exported-container-feishu.desktop").string(),
        "[Desktop Entry]\nType=Application\nName=Feishu (on test-container)\n"
        "Name[zh_CN]=飞书 (on test-container)\nStartupWMClass=bytedance-feishu\nExec=/usr/bin/true\n"));
    apps = list_desktop_apps();
    const auto *feishu = find_desktop_app_for_window(apps, "", "飞书");
    EXPECT(feishu && feishu->id == "exported-container-feishu");
    EXPECT(feishu && feishu->startup_wm_class == "bytedance-feishu");
    EXPECT(find_desktop_app_for_window(apps, "BYTEDANCE-FEISHU", "a conversation") == feishu);
    EXPECT(find_desktop_app_for_window(apps, "exported-container-feishu.desktop", "a conversation") == feishu);
    EXPECT(!find_desktop_app_for_window(apps, "", "unrelated window"));
    if (feishu) {
        auto ambiguous = apps;
        auto second = *feishu;
        second.id = "another-container-feishu";
        ambiguous.push_back(second);
        EXPECT(!find_desktop_app_for_window(ambiguous, "", "飞书"));
        const auto *exact = find_desktop_app_for_window(ambiguous, "exported-container-feishu", "飞书");
        EXPECT(exact && exact->id == "exported-container-feishu");
    }
    fs::remove(app_dir / "exported-container-feishu.desktop");

    const fs::path portable = fs::path(home_dir()) / "Mono Cloud & 中文.AppImage";
    const fs::path shortcut = app_dir / "spinel-portable-demo.desktop";
    EXPECT(write_text_file(shortcut.string(), "[Desktop Entry]\nType=Application\nName=Portable Demo\nExec=\"" +
                           portable.string() + "\" --sample %U\n"));

    std::vector<std::string> argv;
    std::string error;
    EXPECT(!resolve_desktop_app_argv("spinel-portable-demo", argv, error));
    EXPECT(argv.empty() && error.find("找不到可执行文件") != std::string::npos);
    EXPECT(error.find(portable.string()) != std::string::npos);
    EXPECT(find_local_app_shortcut("spinel-portable-demo").reveal_path == portable.parent_path().string());

    EXPECT(write_text_file(portable.string(), "#!/bin/sh\nexit 0\n"));
    fs::permissions(portable, fs::perms::owner_read | fs::perms::owner_write);
    EXPECT(!resolve_desktop_app_argv("spinel-portable-demo", argv, error));
    EXPECT(argv.empty() && error.find("执行权限") != std::string::npos);

    fs::permissions(portable, fs::perms::owner_all);
    EXPECT(resolve_desktop_app_argv("spinel-portable-demo", argv, error));
    EXPECT((argv == std::vector<std::string>{portable.string(), "--sample"} && error.empty()));
    EXPECT(find_local_app_shortcut("spinel-portable-demo").reveal_path == portable.string());
    EXPECT(find_local_app_shortcut("../spinel-portable-demo").shortcut_path.empty());

    EXPECT(write_text_file(shortcut.string(), "[Desktop Entry]\nType=Application\nName=Portable Demo\nExec=env TEST_FLAG=one \"" +
                           portable.string() + "\" %U\n"));
    EXPECT(resolve_desktop_app_argv("spinel-portable-demo", argv, error));
    EXPECT((argv == std::vector<std::string>{"env", "TEST_FLAG=one", portable.string()}));
    const fs::path moved = portable.parent_path() / "saved-portable";
    fs::rename(portable, moved);
    EXPECT(!resolve_desktop_app_argv("spinel-portable-demo", argv, error));
    EXPECT(argv.empty() && error.find(portable.string()) != std::string::npos);
    fs::rename(moved, portable);

    const fs::path bin = fs::path(home_dir()) / "shortcut-test-bin";
    fs::create_directories(bin);
    const auto mock = [&](const std::string &name, const std::string &script) {
        const auto p = bin / name;
        EXPECT(write_text_file(p.string(), "#!/bin/sh\n" + script));
        fs::permissions(p, fs::perms::owner_all);
        return p;
    };
    const char *path_env = std::getenv("PATH");
    const bool had_path = path_env != nullptr;
    const std::string old_path = path_env ? path_env : "";
    setenv("PATH", (bin.string() + ":" + old_path).c_str(), 1);
    mock("spinel-files", "printf '%s\\n' \"$1\" > \"$HOME/location-capture\"\n");
    mock("spinel-terminal", "printf '%s\\n' \"$@\" > \"$HOME/terminal-capture\"\n");
    mock("notify-send", "printf '%s\\n' \"$@\" > \"$HOME/launch-error-capture\"\n");
    const fs::path browser = mock("chrome-test", "printf '%s\\n' \"$TEST_FLAG\" \"$PWD\" \"$@\" > \"$HOME/browser-capture\"\n");
    const auto capture = [](const std::string &name, const std::string &last) {
        const auto path = fs::path(home_dir()) / name;
        for (int i = 0; i < 100; ++i) {
            std::ifstream file(path);
            const std::string value{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
            if (value.ends_with(last + "\n")) return value;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::string{};
    };
    EXPECT(execute_launchpad_app_action("spinel-portable-demo", false, error));
    EXPECT(capture("location-capture", portable.string()) == portable.string() + "\n");
    EXPECT(execute_launchpad_app_action("spinel-portable-demo", true, error));
    EXPECT(error.find("已将快捷方式移到回收站") != std::string::npos);
    EXPECT(!fs::exists(shortcut) && fs::exists(portable));
    EXPECT(!execute_launchpad_app_action("spinel-portable-demo", false, error));
    EXPECT(error.find("找不到应用所在目录") != std::string::npos);

    const auto terminal_file = fs::path(home_dir()) / "shortcut-terminal.desktop";
    EXPECT(write_text_file(terminal_file.string(), "[Desktop Entry]\nType=Application\nName=Terminal Test\n"
                           "Terminal=true\nIcon=terminal-test\nExec=\"" + portable.string() + "\" %i %c %k %% %f\n"));
    launch_desktop_app_file(terminal_file.string());
    EXPECT(capture("terminal-capture", "%") == "--\n" + portable.string() + "\n--icon\nterminal-test\nTerminal Test\n" +
           terminal_file.string() + "\n%\n");

    const auto browser_file = fs::path(home_dir()) / "shortcut-browser.desktop";
    EXPECT(write_text_file(browser_file.string(), "[Desktop Entry]\nType=Application\nName=Browser Test\nPath=" + bin.string() +
                           "\nExec=env \"PATH=" + bin.string() + "\" TEST_FLAG=one chrome-test %U\n"));
    launch_desktop_app_file(browser_file.string());
    const auto browser_capture = capture("browser-capture", "--wayland-text-input-version=3");
    EXPECT(browser_capture.starts_with("one\n" + bin.string() + "\n"));
    EXPECT(browser_capture.find("--ozone-platform=wayland\n--enable-wayland-ime\n") != std::string::npos);

    fs::remove(browser);
    launch_desktop_app_file(browser_file.string());
    const auto launch_error = capture("launch-error-capture", "应用可能已移动或卸载，请重新安装或更新快捷方式。");
    EXPECT(launch_error.find("无法启动「Browser Test」") != std::string::npos);
    EXPECT(launch_error.find("找不到可执行文件：chrome-test") != std::string::npos);

    mock("gamemoderun", "export TEST_GAMEMODE=on\nexec \"$@\"\n");
    mock("mangohud", "export TEST_MANGOHUD=on\nexec \"$@\"\n");
    const auto game = mock("perf-test", "printf '%s\\n' \"$TEST_GAMEMODE\" \"$TEST_MANGOHUD\" ok > \"$HOME/game-capture\"\n");
    const auto game_file = fs::path(home_dir()) / "shortcut-game.desktop";
    EXPECT(write_text_file(game_file.string(), "[Desktop Entry]\nType=Application\nName=Game Test\nCategories=Game;\nExec=\"" +
                           game.string() + "\"\n"));
    launch_desktop_app_file(game_file.string());
    EXPECT(capture("game-capture", "ok") == "on\non\nok\n");

    if (had_path) setenv("PATH", old_path.c_str(), 1);
    else unsetenv("PATH");

    EXPECT(!resolve_desktop_app_argv("spinel-portable-demo", argv, error));
    EXPECT(argv.empty() && error.find("找不到应用快捷方式") != std::string::npos);
}

void test_electron_ime_launch() {
    const fs::path base = fs::path(home_dir()) / "ime-launch";
    const fs::path command = base / "bin/portable-editor";
    const fs::path executable = base / "application/editor";
    const fs::path entry = fs::path(home_dir()) / ".local/share/applications/spinel-ime-editor.desktop";
    EXPECT(write_text_file(executable.string(), "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$HOME/ime-launch/args\"\n"));
    fs::permissions(executable, fs::perms::owner_all);
    EXPECT(write_text_file((executable.parent_path() / "resources/app.asar").string(), "test Electron application"));
    fs::create_directories(command.parent_path());
    fs::create_symlink(executable, command);
    const std::string prefix = "[Desktop Entry]\nType=Application\nName=IME editor\nExec=env PATH=" +
                               command.parent_path().string() + " portable-editor ";
    EXPECT(write_text_file(entry.string(), prefix + "-- %U\n"));
    std::vector<std::string> args;
    std::string error;
    EXPECT(resolve_desktop_app_argv("spinel-ime-editor", args, error));
    EXPECT((args == std::vector<std::string>{"env", "PATH=" + command.parent_path().string(), "portable-editor",
                                            "--ozone-platform=wayland", "--enable-wayland-ime",
                                            "--wayland-text-input-version=3", "--"}));
    launch_desktop_app_file(entry.string());
    std::string captured;
    for (int i = 0; i < 100; ++i) {
        std::ifstream input(base / "args");
        captured.assign(std::istreambuf_iterator<char>(input), {});
        if (captured.ends_with("--\n")) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT(captured == "--ozone-platform=wayland\n--enable-wayland-ime\n--wayland-text-input-version=3\n--\n");

    EXPECT(write_text_file(entry.string(), prefix + "--ozone-platform x11 -- %U\n"));
    EXPECT(resolve_desktop_app_argv("spinel-ime-editor", args, error));
    EXPECT((args == std::vector<std::string>{"env", "PATH=" + command.parent_path().string(), "portable-editor",
                                            "--ozone-platform", "x11", "--"}));
    EXPECT(write_text_file(entry.string(), prefix + "--ozone-platform=wayland --enable-wayland-ime --wayland-text-input-version=1\n"));
    EXPECT(resolve_desktop_app_argv("spinel-ime-editor", args, error));
    EXPECT(std::count(args.begin(), args.end(), "--enable-wayland-ime") == 1);
    EXPECT(std::find(args.begin(), args.end(), "--wayland-text-input-version=1") != args.end());
    EXPECT(std::find(args.begin(), args.end(), "--wayland-text-input-version=3") == args.end());

    // Recognizing ChatGPT by name covers launchers whose runtime is in a container.
    const fs::path chatgpt = base / "bin/ChatGPT";
    fs::copy_file(executable, chatgpt);
    EXPECT(write_text_file(entry.string(), "[Desktop Entry]\nType=Application\nName=Codex\nExec=" + chatgpt.string() + "\n"));
    EXPECT(resolve_desktop_app_argv("spinel-ime-editor", args, error));
    EXPECT(std::find(args.begin(), args.end(), "--enable-wayland-ime") != args.end());

    const fs::path distrobox = base / "bin/distrobox-enter";
    fs::copy_file(executable, distrobox);
    EXPECT(write_text_file(entry.string(), "[Desktop Entry]\nType=Application\nName=Codex container\nExec=" +
                           distrobox.string() + " -n spinel-ubuntu -- chatgpt %U\n"));
    EXPECT(resolve_desktop_app_argv("spinel-ime-editor", args, error));
    EXPECT((args == std::vector<std::string>{distrobox.string(), "-n", "spinel-ubuntu", "--", "chatgpt",
                                            "--ozone-platform=wayland", "--enable-wayland-ime",
                                            "--wayland-text-input-version=3"}));

    // The Codex CLI remains an ordinary terminal command.
    const fs::path cli = base / "bin/codex";
    fs::copy_file(executable, cli);
    EXPECT(write_text_file(entry.string(), "[Desktop Entry]\nType=Application\nName=Codex CLI\nExec=" + cli.string() + "\n"));
    EXPECT(resolve_desktop_app_argv("spinel-ime-editor", args, error));
    EXPECT((args == std::vector<std::string>{cli.string()}));
    fs::remove(entry);
}

void test_wine_app_catalog() {
    const auto prefix = spinel_wine_prefix();
    const auto drive = prefix / "drive_c";
    const auto shortcut_dir = fs::path(g_get_user_data_dir()) / "applications/wine/Programs/7-Zip";
    const auto link = drive / "ProgramData/Start Menu/7-Zip File Manager.lnk";
    const auto shortcut = shortcut_dir / "7-Zip File Manager.desktop";
    const std::string exec_tail = R"(" wine "C:\\\\ProgramData\\\\Start Menu\\\\7-Zip File Manager.lnk")";
    const std::string contents = "[Desktop Entry]\nType=Application\nName=7-Zip File Manager\n"
                                 "StartupWMClass=7zfm.exe\nExec=env \"WINEPREFIX=";
    EXPECT(write_text_file(link.string(), "Wine start-menu shortcut"));
    EXPECT(write_text_file(shortcut.string(), contents + prefix.string() + exec_tail + "\n"));
    EXPECT(write_text_file((shortcut_dir / "Other Prefix.desktop").string(),
                          contents + prefix.string() + "-other" + exec_tail + "\n"));

    const auto installed = parse_wine_uninstall_registry(R"registry(Windows Registry Editor Version 5.00

[HKEY_LOCAL_MACHINE\Software\Uninstall\7-Zip]
"DisplayName"="7-Zip 26.06 (x64)"
"UninstallString"="uninstall.exe"

[HKEY_LOCAL_MACHINE\Software\Uninstall\应用]
"DisplayName"="示例应用"
"WindowsInstaller"=dword:00000001

[HKEY_LOCAL_MACHINE\Software\Uninstall\System]
"DisplayName"="System component"
"WindowsInstaller"=dword:00000001
"SystemComponent"=dword:00000001

[HKEY_LOCAL_MACHINE\Software\Uninstall\EscapedChinese]
"DisplayName"="\x5d29\x574f\xff1a\x661f\x7a79\x94c1\x9053\xd83d\xde00"
"UninstallString"="uninstall.exe"

[HKEY_LOCAL_MACHINE\Software\Uninstall\MonoRuntime]
"DisplayName"="Wine Mono Runtime"
"WindowsInstaller"=dword:00000001

[HKEY_LOCAL_MACHINE\Software\Uninstall\MonoSupport]
"DisplayName"="Wine Mono Windows Support"
"WindowsInstaller"=dword:00000001

[HKEY_LOCAL_MACHINE\Software\Uninstall\Gecko]
"DisplayName"="Wine Gecko (64-bit)"
"UninstallString"="uninstall.exe"

[HKEY_LOCAL_MACHINE\Software\Uninstall\7-Zip\Features]
"DisplayName"="Not an installed application"
"UninstallString"="uninstall.exe"
)registry", R"(HKEY_LOCAL_MACHINE\Software\Uninstall)");
    EXPECT(installed.size() == 3);
    if (installed.size() != 3) return;
    EXPECT(installed[1].name == "示例应用");
    EXPECT(installed[1].key == "应用");
    EXPECT(installed[2].name == "崩坏：星穹铁道😀");
    const auto shortcuts = list_wine_shortcuts();
    EXPECT(shortcuts.size() == 1);
    if (shortcuts.size() != 1) return;
    EXPECT(shortcuts[0].link == fs::canonical(link));
    EXPECT(find_wine_app_shortcut(installed[0], shortcuts) == &shortcuts[0]);
    EXPECT(find_wine_app_shortcut(installed[1], shortcuts) == nullptr);
    EXPECT(write_text_file((prefix / "system.reg").string(),
        "WINE REGISTRY Version 2\n\n[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Uninstall\\\\TestApp] 1234\n"
        "\"DisplayName\"=\"示例应用\"\n\"UninstallString\"=\"uninstall.exe\"\n"));
    std::vector<WineInstalledApp> native_apps;
    EXPECT(list_wine_installed_apps(native_apps, nullptr));
    EXPECT(std::ranges::any_of(native_apps, [](const auto &app) { return app.name == "示例应用" && app.key == "TestApp"; }));
    EXPECT(std::ranges::any_of(list_desktop_apps(), [&](const auto &app) {
        return app.id == shortcuts[0].id && app.name == "7-Zip File Manager";
    }));
    const fs::path native_link = drive / "ProgramData/Microsoft/Windows/Start Menu/Programs/独立游戏.lnk";
    EXPECT(write_text_file(native_link.string(), "installer-created link without winemenubuilder"));
    const auto native_shortcuts = list_wine_shortcuts();
    EXPECT(std::ranges::any_of(native_shortcuts, [&](const auto &app) {
        return app.link == native_link && app.name == "独立游戏" && app.id.starts_with("wine:windows/");
    }));
    fs::remove(native_link);
    fs::remove(link);
    EXPECT(list_wine_shortcuts().empty());
}

void test_steam_library() {
    PerfConfig compact;
    compact.gamemode = true;
    compact.mangohud = "compact";
    compact.fps_limit = 60;
    compact.fsr = false;
    compact.render_res = "native";
    std::string opts_compact = build_steam_launch_options(compact);
    EXPECT(opts_compact.find("gamemoderun") != std::string::npos);
    EXPECT(opts_compact.find("-r 60") != std::string::npos);
    EXPECT(opts_compact.find("--mangoapp") != std::string::npos);
    EXPECT(opts_compact.find("%command%") != std::string::npos);

    PerfConfig compact_direct;
    compact_direct.gamemode = true;
    compact_direct.mangohud = "compact";
    compact_direct.fps_limit = 0;
    compact_direct.fsr = false;
    compact_direct.render_res = "native";
    std::string opts_direct = build_steam_launch_options(compact_direct);
    EXPECT(opts_direct == "gamemoderun mangohud %command%");
    EXPECT(merge_steam_launch_options(
               "VKD3D_CONFIG=dxr,dxr11 PROTON_ENABLE_NVAPI=1 gamemoderun mangohud %command% -dx12",
               "gamemoderun %command%") ==
           "VKD3D_CONFIG=dxr,dxr11 PROTON_ENABLE_NVAPI=1 gamemoderun %command% -dx12");
    EXPECT(merge_steam_launch_options(
               "PROTON_ENABLE_NVAPI=1 gamescope -f -w 1280 -h 720 --mangoapp -- %command%",
               "gamemoderun mangohud %command%") ==
           "PROTON_ENABLE_NVAPI=1 gamemoderun mangohud %command%");

    PerfConfig fsr_cfg;
    fsr_cfg.gamemode = false;
    fsr_cfg.mangohud = "off";
    fsr_cfg.fsr = true;
    fsr_cfg.render_res = "720p";
    std::string opts_fsr = build_steam_launch_options(fsr_cfg);
    EXPECT(opts_fsr.find("MANGOHUD=1") == std::string::npos);
    EXPECT(opts_fsr.find("mangohud") == std::string::npos);
    EXPECT(opts_fsr.find("gamescope") != std::string::npos);
    EXPECT(opts_fsr.find("-w 1280 -h 720") != std::string::npos);
    EXPECT(opts_fsr.find("-F fsr") != std::string::npos);

    // Mock primary + secondary Steam library discovery & Proton filtering
    fs::path root1 = fs::path(home_dir()) / ".local/share/Steam";
    fs::path root2 = fs::path(home_dir()) / "Games/SteamLib2";
    fs::create_directories(root1 / "steamapps");
    fs::create_directories(root2 / "steamapps");

    std::ostringstream vdf;
    vdf << "\"libraryfolders\"\n{\n"
        << "\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" << root1.string() << "\"\n\t}\n"
        << "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" << root2.string() << "\"\n\t}\n}\n";
    EXPECT(write_text_file((root1 / "steamapps/libraryfolders.vdf").string(), vdf.str()));

    EXPECT(write_text_file((root1 / "steamapps/appmanifest_730.acf").string(),
                           "\"AppState\"\n{\n\t\"appid\"\t\"730\"\n\t\"name\"\t\"Counter-Strike 2\"\n\t\"SizeOnDisk\"\t\"35000000000\"\n}\n"));
    EXPECT(write_text_file((root2 / "steamapps/appmanifest_228980.acf").string(),
                           "\"AppState\"\n{\n\t\"appid\"\t\"228980\"\n\t\"name\"\t\"Steamworks Common Redistributables\"\n}\n"));
    EXPECT(write_text_file((root2 / "steamapps/appmanifest_1493710.acf").string(),
                           "\"AppState\"\n{\n\t\"appid\"\t\"1493710\"\n\t\"name\"\t\"Proton Experimental\"\n}\n"));

    auto games = list_steam_games();
    EXPECT(games.size() == 1);
    if (!games.empty()) {
        EXPECT(games[0].appid == "730");
        EXPECT(games[0].name == "Counter-Strike 2");
        EXPECT(games[0].size_bytes == 35000000000LL);
    }

    fs::path localcfg = root1 / "userdata/12345/config/localconfig.vdf";
    EXPECT(write_text_file(localcfg.string(),
                           "\"UserLocalConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n\t\t\t\t\"apps\"\n\t\t\t\t{\n\t\t\t\t\t\"730\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LastPlayed\"\t\"0\"\n\t\t\t\t\t}\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n"));
    auto applied = apply_perf_to_steam_configs(compact);
    EXPECT(applied.games_updated == 1);
    EXPECT(applied.configs_updated == 1);

    // Per-game performance override & resolution check
    GamePerfOverride ov;
    ov.appid = "730";
    ov.enabled = true;
    ov.mangohud = "off";
    ov.fps_limit = 90;
    ov.fsr = true;
    ov.gamemode = false;
    ov.render_res = "720p";
    EXPECT(save_game_override(ov));
    PerfConfig eff = resolve_perf_for_appid("730", compact);
    EXPECT(eff.mangohud == "off");
    EXPECT(eff.fps_limit == 90);
    EXPECT(eff.fsr == true);
    EXPECT(eff.gamemode == false);
    EXPECT(eff.render_res == "720p");
    EXPECT(resolve_perf_for_appid("999999", compact).fps_limit == 60);

    auto ov_applied = apply_perf_to_steam_configs(compact);
    EXPECT(ov_applied.games_updated == 1);
    std::ifstream lcfg_ifs(localcfg);
    std::ostringstream lcfg_buf;
    lcfg_buf << lcfg_ifs.rdbuf();
    EXPECT(lcfg_buf.str().find("-r 90 -F fsr") != std::string::npos);

    EXPECT(clear_game_override("730"));
    EXPECT(resolve_perf_for_appid("730", compact).fps_limit == 60);

    // Storage & cache scanning / cleanup
    EXPECT(write_text_file((root1 / "steamapps/shadercache/730/shader.bin").string(), "0123456789"));
    EXPECT(write_text_file((root1 / "steamapps/downloading/730/chunk.part").string(), "abcdef"));
    EXPECT(write_text_file((fs::path(spinel_state_dir()) / "apps.log").string(), "log-line\n"));
    CacheStorageStats before = scan_storage_caches();
    EXPECT(before.shadercache_bytes == 10);
    EXPECT(before.downloading_bytes == 6);
    EXPECT(before.logs_bytes == 9);
    clean_storage_caches(nullptr, "steam:clean-caches\ntargets=shadercache,downloading,logs");
    CacheStorageStats after = scan_storage_caches();
    EXPECT(after.shadercache_bytes == 0);
    EXPECT(after.downloading_bytes == 0);
    EXPECT(after.logs_bytes == 0);
}

void test_async_tasks_and_files_ops() {
    // Tracked async task deduplication and graceful drain
    std::atomic<int> runs{0};
    std::atomic<bool> hold{true};
    EXPECT(launch_async_task("unit:dedup", [&]() {
        ++runs;
        while (hold.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }));
    EXPECT(!launch_async_task("unit:dedup", [&]() { ++runs; }));
    hold.store(false);
    wait_all_async_tasks(1000);
    EXPECT(runs.load() == 1);
    EXPECT(launch_async_task("unit:dedup", [&]() { ++runs; }));
    wait_all_async_tasks(1000);
    EXPECT(runs.load() == 2);

    // Pure Spinel Files operations
    EXPECT(spinel::files::format_size(512) == "512 B");
    EXPECT(spinel::files::format_size(1536) == "1.5 KB");
    EXPECT(spinel::files::format_perms(fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read) == "rw-r-----");
    EXPECT(spinel::files::is_archive_file("/tmp/archive.tar.zst"));
    EXPECT(spinel::files::is_archive_file("/tmp/DEMO.ZIP"));
    EXPECT(!spinel::files::is_archive_file("/tmp/notes.txt"));
    EXPECT(spinel::files::strip_archive_ext("project.tar.gz") == "project");
    EXPECT(spinel::files::strip_archive_ext("bundle.zip") == "bundle");
    EXPECT(spinel::files::is_script_or_appimage("/opt/Obsidian-1.6.AppImage"));
    EXPECT(!spinel::files::is_script_or_appimage("/opt/readme.md"));
    EXPECT(spinel::files::is_image_file("/tmp/photo.WEBP"));
    EXPECT(!spinel::files::is_image_file("/tmp/photo.txt"));
    EXPECT(spinel::files::is_text_previewable_file("/tmp/CMakeLists.txt"));
    EXPECT(spinel::files::is_text_previewable_file("/tmp/notes.md"));
    EXPECT(!spinel::files::is_text_previewable_file("/tmp/archive.tar.zst"));
    EXPECT(spinel::files::sanitize_app_slug("My_Cool.App 2") == "my-cool-app-2");
    EXPECT(spinel::files::guess_friendly_app_name("/tmp/obsidian-1.6.AppImage") == "Obsidian-1.6");
    EXPECT(spinel::files::sanitize_url_scheme("MyApp+Test://open") == "myapp+test");

    // Text preview sanitization + truncation + binary detection
    const fs::path ops_root = fs::path(home_dir()) / "files-ops-test";
    const fs::path text_file = ops_root / "sample.txt";
    EXPECT(write_text_file(text_file.string(), "hello 世界\nline2"));
    bool trunc = true, bin = true;
    EXPECT(spinel::files::read_text_preview(text_file, 64, trunc, bin) == "hello 世界\nline2");
    EXPECT(!trunc && !bin);
    EXPECT(spinel::files::read_text_preview(text_file, 5, trunc, bin) == "hello");
    EXPECT(trunc && !bin);
    const fs::path bin_file = ops_root / "blob.dat";
    {
        std::ofstream ofs(bin_file, std::ios::binary);
        const char bytes[] = {'a', 'b', '\0', 'c'};
        ofs.write(bytes, sizeof(bytes));
    }
    EXPECT(spinel::files::read_text_preview(bin_file, 64, trunc, bin).empty() && bin);

    // Drag-path serialization & move/copy helpers
    std::string payload = spinel::files::encode_drag_paths({ops_root / "a b.txt", ops_root / "dir"});
    auto decoded = spinel::files::decode_drag_paths(payload);
    EXPECT(decoded.size() == 2);
    EXPECT(decoded[0] == (ops_root / "a b.txt"));
    EXPECT(decoded[1] == (ops_root / "dir"));
    auto uri_decoded = spinel::files::decode_drag_paths("file:///tmp/my%20doc.txt\n# comment\n");
    EXPECT(uri_decoded.size() == 1 && uri_decoded[0] == fs::path("/tmp/my doc.txt"));

    const fs::path src_dir = ops_root / "src_dir";
    const fs::path dst_dir = ops_root / "dst_dir";
    fs::create_directories(src_dir / "nested");
    fs::create_directories(dst_dir);
    EXPECT(spinel::files::is_same_or_subpath(src_dir / "nested", src_dir));
    EXPECT(!spinel::files::is_same_or_subpath(dst_dir, src_dir));

    std::vector<fs::path> moved_out;
    std::string move_err;
    EXPECT(!spinel::files::move_or_copy_paths_to_dir({src_dir}, src_dir / "nested", false, moved_out, move_err));
    EXPECT(!move_err.empty());
    EXPECT(spinel::files::move_or_copy_paths_to_dir({text_file}, ops_root, true, moved_out, move_err));
    EXPECT(moved_out.size() == 1 && moved_out[0].filename() == "sample (副本).txt");
    EXPECT(spinel::files::move_or_copy_paths_to_dir({moved_out[0]}, dst_dir, false, moved_out, move_err));
    EXPECT(moved_out.size() == 1 && fs::exists(dst_dir / "sample (副本).txt"));
    EXPECT(!fs::exists(ops_root / "sample (副本).txt"));

    // Crash log extraction and early-exit handler verification
    const std::string raw_log =
        "[App:demo] $ demo-bin --start\n"
        "vkQueuePresentKHR(): VK_SUBOPTIMAL_KHR\n"
        "error while loading shared libraries: libfoo.so: cannot open shared object file\n"
        "Fatal startup failure\n";
    const std::string tail = extract_crash_log_tail(raw_log);
    EXPECT(tail.find("vkQueuePresentKHR") == std::string::npos);
    EXPECT(tail.find("libfoo.so") != std::string::npos);
    EXPECT(tail.find("Fatal startup failure") != std::string::npos);

    struct EarlyState {
        std::atomic<bool> called{false};
        std::atomic<int> code{-1};
        std::string tag;
    };
    static EarlyState *g_early_ptr = nullptr;
    EarlyState early;
    g_early_ptr = &early;
    set_spawn_early_exit_handler(+[](const std::string &t, int c, int, const std::string &) {
        if (g_early_ptr) {
            g_early_ptr->tag = t;
            g_early_ptr->code.store(c);
            g_early_ptr->called.store(true);
        }
    });
    spawn_argv_logged({"sh", "-c", "echo boom >&2; exit 42"}, "App:crash-test");
    for (int i = 0; i < 60 && !early.called.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    set_spawn_early_exit_handler(nullptr);
    g_early_ptr = nullptr;
    EXPECT(early.called.load());
    EXPECT(early.code.load() == 42);
    EXPECT(early.tag == "App:crash-test");

    // The core treats every nonzero application exit identically.
    g_early_ptr = &early; early.called.store(false);
    set_spawn_early_exit_handler(+[](const std::string &, int code, int, const std::string &) {
        if (g_early_ptr) { g_early_ptr->code.store(code); g_early_ptr->called.store(true); }
    });
    spawn_argv_logged({"sh", "-c", "exit 34"}, "App:generic-34");
    for (int i = 0; i < 60 && !early.called.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT(early.called.load() && early.code.load() == 34);
    set_spawn_early_exit_handler(nullptr); g_early_ptr = nullptr;

    // Disk volume mount parsing ("此电脑" drive & space summary)
    const std::string sample_mounts =
        "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
        "/dev/nvme0n1p3 / btrfs rw,relatime,ssd 0 0\n"
        "/dev/nvme0n1p3 /home btrfs rw,relatime,ssd,subvol=/@home 0 0\n"
        "/dev/nvme0n1p1 /boot vfat rw,relatime 0 0\n"
        "/dev/nvme0n1p2 /mnt/ssd3000 ntfs3 rw,relatime 0 0\n"
        "/dev/sda1 /run/media/allen/My\\040USB exfat rw,nosuid,nodev 0 0\n";
    auto vols = spinel::files::parse_mounts_text(sample_mounts);
    EXPECT(vols.size() == 3);
    EXPECT(vols[0].mount_path == fs::path("/") && vols[0].name == "系统盘" && vols[0].is_system);
    EXPECT(vols[1].mount_path == fs::path("/mnt/ssd3000") && vols[1].name == "ssd3000");
    EXPECT(vols[2].mount_path == fs::path("/run/media/allen/My USB") && vols[2].name == "My USB" && vols[2].removable);

    auto live_vols = spinel::files::list_disk_volumes();
    EXPECT(!live_vols.empty());
    EXPECT(live_vols[0].total_bytes > 0);
}

void test_greeter_ipc() {
    auto users = spinel::greeter::list_login_users();
    // Should never include the dedicated greeter service user
    for (const auto &u : users) {
        EXPECT(u.username != "greeter");
    }

    auto read_pkt = [](int fd, std::string &out) -> bool {
        uint32_t len = 0;
        size_t got = 0;
        auto *lp = reinterpret_cast<uint8_t *>(&len);
        while (got < sizeof(len)) {
            ssize_t n = ::recv(fd, lp + got, sizeof(len) - got, 0);
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        if (len == 0 || len > 65536) return false;
        out.assign(len, '\0');
        got = 0;
        while (got < len) {
            ssize_t n = ::recv(fd, out.data() + got, len - got, 0);
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        return true;
    };
    auto send_pkt = [](int fd, const std::string &json) -> bool {
        uint32_t len = static_cast<uint32_t>(json.size());
        return ::send(fd, &len, sizeof(len), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(len)) &&
               ::send(fd, json.data(), json.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(json.size());
    };

    fs::path sock_path = fs::path(home_dir()) / "greetd-mock.sock";
    ::unlink(sock_path.c_str());
    int srv = ::socket(AF_UNIX, SOCK_STREAM, 0);
    EXPECT(srv >= 0);
    if (srv < 0) return;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path.c_str());
    EXPECT(::bind(srv, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    EXPECT(::listen(srv, 4) == 0);

    std::atomic<bool> saw_cancel{false};
    std::thread mock_greetd([&]() {
        for (int conn_idx = 0; conn_idx < 2; ++conn_idx) {
            int cfd = ::accept(srv, nullptr, nullptr);
            if (cfd < 0) break;
            std::string msg;
            if (read_pkt(cfd, msg) && msg.find("\"create_session\"") != std::string::npos) {
                send_pkt(cfd, "{\"type\":\"auth_message\",\"auth_message_type\":\"secret\",\"auth_message\":\"Password: \"}");
                std::string auth_reply;
                if (read_pkt(cfd, auth_reply)) {
                    if (auth_reply.find("\"correct-secret\"") != std::string::npos) {
                        send_pkt(cfd, "{\"type\":\"success\"}");
                        std::string start_req;
                        if (read_pkt(cfd, start_req) && start_req.find("/usr/local/bin/start-spinel-desktop") != std::string::npos) {
                            send_pkt(cfd, "{\"type\":\"success\"}");
                        }
                    } else {
                        send_pkt(cfd, "{\"type\":\"error\",\"error_type\":\"auth_error\",\"description\":\"Authentication failure\"}");
                        std::string cancel_req;
                        if (read_pkt(cfd, cancel_req) && cancel_req.find("\"cancel_session\"") != std::string::npos) {
                            saw_cancel.store(true);
                            send_pkt(cfd, "{\"type\":\"success\"}");
                        }
                    }
                }
            }
            ::close(cfd);
        }
    });

    auto ok_res = spinel::greeter::authenticate_and_start_session(
        sock_path.string(), "alice", "correct-secret", {"/usr/local/bin/start-spinel-desktop"});
    EXPECT(ok_res.outcome == spinel::greeter::AuthOutcome::Success);

    auto bad_res = spinel::greeter::authenticate_and_start_session(
        sock_path.string(), "alice", "wrong-secret", {"/usr/local/bin/start-spinel-desktop"});
    EXPECT(bad_res.outcome == spinel::greeter::AuthOutcome::AuthFailed);

    mock_greetd.join();
    EXPECT(saw_cancel.load());
    ::close(srv);
    ::unlink(sock_path.c_str());
}

void test_portable_app_url_scheme_detection() {
    using namespace spinel::files;

    std::error_code ec;
    fs::path base = fs::temp_directory_path() / ("spinel-scheme-test-" + std::to_string(::getpid()));
    fs::remove_all(base, ec);

    // 1. Multi-scheme input parsing & safety filtering
    auto multi = parse_url_schemes_input("antigravity://, https:// , feishu; lark 123bad");
    EXPECT(multi.size() == 3);
    EXPECT(multi[0] == "antigravity" && multi[1] == "feishu" && multi[2] == "lark");

    // 2. Unquoted vs quoted Exec= formatting (keeps xdg-open first_word working)
    EXPECT(format_desktop_exec_path("/home/user/Downloads/Antigravity-x64/antigravity") ==
           "/home/user/Downloads/Antigravity-x64/antigravity");
    EXPECT(format_desktop_exec_path("/home/user/My Apps/antigravity") ==
           "\"/home/user/My Apps/antigravity\"");

    std::string desk = build_user_desktop_entry_content(
        "/opt/Antigravity/antigravity", "Antigravity", "antigravity", "antigravity, antigravity-alt", false);
    EXPECT(desk.find("Exec=/opt/Antigravity/antigravity %U\n") != std::string::npos);
    EXPECT(desk.find("MimeType=x-scheme-handler/antigravity;x-scheme-handler/antigravity-alt;\n") != std::string::npos);

    // 3. Nearby .desktop scheme detection
    fs::path app1 = base / "app_desktop";
    fs::create_directories(app1, ec);
    EXPECT(write_text_file((app1 / "demo.desktop").string(),
                           "[Desktop Entry]\nName=Demo\nMimeType=text/plain;x-scheme-handler/cursor;\n"));
    auto d1 = detect_app_url_schemes(app1 / "cursor");
    EXPECT(d1.size() == 1 && d1[0] == "cursor");

    // 4. Unpacked Electron resources/app/product.json urlProtocol detection
    fs::path app2 = base / "app_product";
    fs::create_directories(app2 / "resources/app", ec);
    EXPECT(write_text_file((app2 / "resources/app/product.json").string(),
                           "{\"nameShort\":\"Code\",\"urlProtocol\":\"vscode\"}\n"));
    auto d2 = detect_app_url_schemes(app2 / "code");
    EXPECT(d2.size() == 1 && d2[0] == "vscode");

    // 5. Packed Electron resources/app.asar package.json name detection
    fs::path app3 = base / "app_asar";
    fs::create_directories(app3 / "resources", ec);
    std::string pkg = R"({"name":"antigravity","productName":"Antigravity"})";
    std::string header_json = std::string(R"({"files":{"package.json":{"size":)") +
                              std::to_string(pkg.size()) + R"(,"offset":"0"}}})";
    auto pad4 = [](uint32_t n) -> uint32_t { return (n + 3u) & ~3u; };
    uint32_t jlen = static_cast<uint32_t>(header_json.size());
    uint32_t jaligned = pad4(jlen);
    uint32_t pickle_sz = 8u + jaligned;
    auto push_u32 = [](std::string &buf, uint32_t v) {
        buf.push_back(static_cast<char>(v & 0xFF));
        buf.push_back(static_cast<char>((v >> 8) & 0xFF));
        buf.push_back(static_cast<char>((v >> 16) & 0xFF));
        buf.push_back(static_cast<char>((v >> 24) & 0xFF));
    };
    std::string asar_bytes;
    push_u32(asar_bytes, 4u);
    push_u32(asar_bytes, pickle_sz);
    push_u32(asar_bytes, pickle_sz - 4u);
    push_u32(asar_bytes, jlen);
    asar_bytes += header_json;
    asar_bytes.append(jaligned - jlen, '\0');
    asar_bytes += pkg;
    {
        std::ofstream ofs(app3 / "resources/app.asar", std::ios::binary);
        ofs.write(asar_bytes.data(), static_cast<std::streamsize>(asar_bytes.size()));
    }
    auto d3 = detect_app_url_schemes(app3 / "antigravity");
    EXPECT(d3.size() == 1 && d3[0] == "antigravity");

    fs::remove_all(base, ec);
}


}  // namespace

void run_core_tests() {
    test_common_utils();
    run_steam_compat_tests();
    run_background_tests();
    test_wine_launch();
    test_wine_proxy_fields();
    test_shared_proton_discovery();
    test_shared_proton_launch();
    test_proxy_routes();
    test_input_defaults();
    test_file_associations();
    test_trash_restore();
    test_theme_and_wallpaper();
    test_desktop_apps();
    test_electron_ime_launch();
    test_wine_app_catalog();
    test_steam_library();
    test_async_tasks_and_files_ops();
    test_greeter_ipc();
    test_portable_app_url_scheme_detection();
    run_store_tests();
    run_app_management_tests();
}

}  // namespace spinel_test
