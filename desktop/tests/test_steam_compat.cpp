#include "test_harness.hpp"
#include "steam_compat_config.hpp"
#include "window_identity.hpp"

namespace spinel_test {
namespace {
std::string config(const std::string &mapping) {
    return "\"InstallConfigStore\" { \"Software\" { \"Valve\" { \"Steam\" { " + mapping + " } } } }\n";
}

void config_migration() {
    using spinel::steam::normalize_steam_compat_config;
    const auto before = config(
        "// Fake comment { \"CompatToolMapping\" }\n"
        "\"CompatToolMapping\" { \"0\" { \"name\" \"dwproton-selected\" \"config\" \"\" \"Priority\" \"250\" } "
        "\"4126310\" { \"name\" \"per-game-tool\" \"priority\" \"250\" } } \"other\" \"a \\\"quoted\\\" { value }\"");
    auto expected = before;
    expected.replace(expected.find("\"Priority\" \"250\""), 16, "\"Priority\" \"75\"");
    EXPECT(normalize_steam_compat_config(before) == expected);
    EXPECT(normalize_steam_compat_config(expected) == expected);
    const auto lower = config("\"CompatToolMapping\" { \"0\" { \"priority\" \"50\" } }");
    EXPECT(normalize_steam_compat_config(lower) == lower);
    const auto no_global = config("\"CompatToolMapping\" { \"123\" { \"priority\" \"250\" } }");
    EXPECT(normalize_steam_compat_config(no_global) == no_global);
    const auto fresh = normalize_steam_compat_config(config(""));
    EXPECT(fresh && fresh->find("\"priority\" \"75\"") != std::string::npos);
    EXPECT(fresh && fresh->find("proton_experimental") != std::string::npos);
    EXPECT(fresh && normalize_steam_compat_config(*fresh) == fresh);
    EXPECT(!normalize_steam_compat_config(before.substr(0, before.size() - 4)));
    EXPECT(!normalize_steam_compat_config(config("\"CompatToolMapping\" { \"0\" { \"priority\" \"250\" \"Priority\" \"75\" } }")));
    EXPECT(!normalize_steam_compat_config(config("\"CompatToolMapping\" { \"0\" {} \"0\" {} }")));
    EXPECT(!normalize_steam_compat_config(config("\"CompatToolMapping\" { \"0\" { \"priority\" \"250evil\" } }")));
    EXPECT(!normalize_steam_compat_config("\"Elsewhere\" { \"Steam\" {} }"));

    const auto base = fs::path(home_dir()) / "steam-compat-migration";
    fs::create_directories(base / "bin");
    struct Restore {
        std::string task_home, task_path;
        ~Restore() { setenv("HOME", task_home.c_str(), 1); setenv("PATH", task_path.c_str(), 1); }
    } restore{home_dir(), std::getenv("PATH") ? std::getenv("PATH") : ""};
    setenv("HOME", base.c_str(), 1);
    setenv("PATH", (base.string() + "/bin:" + restore.task_path).c_str(), 1);
    const auto pgrep = base / "bin/pgrep";
    const auto file = base / ".local/share/Steam/config/config.vdf";
    const fs::path backup = file.string() + ".before-spinel-global-compat";
    const auto sentinel = base / ".config/spinelos/windows-apps/existing.json";
    EXPECT(write_text_file(sentinel.string(), "fixed-system-runtime\n"));
    EXPECT(write_text_file(file.string(), before));
    auto running = [&](bool active) {
        EXPECT(write_text_file(pgrep.string(), active ? "#!/bin/sh\nexit 0\n" : "#!/bin/sh\nexit 1\n"));
        fs::permissions(pgrep, fs::perms::owner_exec, fs::perm_options::add);
    };
    auto read = [](const fs::path &path) {
        std::ifstream stream(path);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    };
    running(true); ensure_steam_play_preconfig();
    EXPECT(read(file) == before && !fs::exists(backup));
    running(false); ensure_steam_play_preconfig();
    EXPECT(read(file) == expected && read(backup) == before);
    EXPECT((fs::status(backup).permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
    ensure_steam_play_preconfig();
    EXPECT(read(backup) == before && read(sentinel) == "fixed-system-runtime\n");
    EXPECT(write_text_file(file.string(), "malformed config"));
    ensure_steam_play_preconfig(); EXPECT(read(file) == "malformed config");
    fs::remove(file);
    const auto target = base / "externally-managed.vdf";
    EXPECT(write_text_file(target.string(), before));
    fs::create_symlink(target, file);
    ensure_steam_play_preconfig(); EXPECT(read(target) == before && fs::is_symlink(file));
    fs::remove(file); ensure_steam_play_preconfig();
    EXPECT(normalize_steam_compat_config(read(file)) == read(file));
    EXPECT(read(file).find("\"priority\" \"75\"") != std::string::npos);
}

void proton_window_identity() {
    using namespace spinel::window_identity;
    EXPECT(is_generic_proton_app_id("STEAM_APP_DEFAULT"));
    EXPECT(is_generic_proton_app_id("steam_app_0"));
    EXPECT(!is_generic_proton_app_id("steam_app_4126310"));
    EXPECT(!matches_term("steam_app_default", "米哈游启动器", "steam"));
    EXPECT(!matches_term("steam_app_4126310", "游戏", "steam"));
    EXPECT(matches_term("steam_app_4126310", "游戏", "steam_app_4126310"));
    EXPECT(matches_term("steam_app_default", "米哈游启动器", "米哈游启动器"));
    EXPECT(matches_term("steamwebhelper", "Steam", "steam"));
    EXPECT(app_match_text("steam_app_default", "米哈游启动器") == "米哈游启动器");
    // Dedicated non-empty app_ids must not match against window titles.
    EXPECT(!matches_term("Antigravity", "onetext - Antigravity", "onetext"));
    EXPECT(!matches_term("org.spinelos.terminal", "/home/allen/Code/onetext", "onetext"));
    EXPECT(matches_term("dev.onetext.OneText", "untitled.md — Code — OneText", "dev.onetext.onetext"));
    EXPECT(matches_term("org.spinelos.webui", "Spinel OS 系统设置", "spinel os 系统设置"));
    EXPECT(!matches_term("md.obsidian.Obsidian", "Obsidian", "obs"));
    EXPECT(matches_term("com.obsproject.Studio", "OBS", "com.obsproject.studio"));
    EXPECT(!matches_term("", "Football Manager 2027", "foot"));
    EXPECT(matches_term("foot", "foot", "foot"));
    EXPECT(app_match_text("dev.onetext.OneText", "untitled-2.md — Code — OneText") == "dev.onetext.OneText");
    EXPECT(app_match_text("org.spinelos.webui", "Spinel OS 系统设置") == "org.spinelos.webui Spinel OS 系统设置");

    struct TestPin { std::vector<std::string> win_match; };
    const std::vector<TestPin> pins = {
        {{"dev.onetext.onetext", "onetext"}},
        {{"spinel os 系统设置", "spinelos 系统设置"}},
        {{"dev.onetext.onetext", "onetext"}},
    };
    const std::vector<DockWindowMatchInput> open_wins = {
        {1, "Antigravity", "onetext - Antigravity", false},
        {2, "org.spinelos.terminal", "/home/allen/Code/onetext", false},
        {3, "dev.onetext.OneText", "untitled-2.md — Code 等 2 个项目 — OneText", true},
        {4, "org.spinelos.webui", "Spinel OS 系统设置", false},
    };
    const auto assigned = match_pins_to_windows(pins, open_wins);
    EXPECT(assigned.size() == 3);
    EXPECT(assigned[0] == 2);  // OneText pin matches real OneText window (index 2, id 3)
    EXPECT(assigned[1] == 3);  // WebUI settings pin still matches by title
    EXPECT(assigned[2] == -1); // Second overlapping pin must not steal the same window

    const std::vector<DockWindowMatchInput> closed_onetext = {
        {1, "Antigravity", "onetext - Antigravity", true},
        {2, "org.spinelos.terminal", "/home/allen/Code/onetext", false},
    };
    const auto closed_assigned = match_pins_to_windows(std::vector<TestPin>{{{"dev.onetext.onetext", "onetext"}}}, closed_onetext);
    EXPECT(closed_assigned[0] == -1);
    std::vector<DesktopAppInfo> apps(3);
    apps[0].id = "steam"; apps[0].name = "Steam"; apps[0].startup_wm_class = "steam";
    apps[1].id = "wine-hoyo"; apps[1].name = "米哈游启动器"; apps[1].startup_wm_class = "steam_app_default";
    apps[2].id = "wine-other"; apps[2].name = "另一个应用"; apps[2].startup_wm_class = "steam_app_default";
    EXPECT(find_desktop_app_for_window(apps, "steam_app_default", "米哈游启动器") == &apps[1]);
    EXPECT(find_desktop_app_for_window(apps, "steam_app_default", "另一个应用") == &apps[2]);
    EXPECT(!find_desktop_app_for_window(apps, "steam_app_default", ""));
    EXPECT(find_desktop_app_for_window(apps, "steam", "Steam") == &apps[0]);
    const auto names = derive_app_quit_process_names("steam_app_default", "米哈游启动器");
    EXPECT(std::find(names.begin(), names.end(), "steam") == names.end());
    EXPECT(std::find(names.begin(), names.end(), "steamwebhelper") == names.end());
}
}  // namespace

void run_steam_compat_tests() {
    config_migration();
    proton_window_identity();
}
}  // namespace spinel_test
