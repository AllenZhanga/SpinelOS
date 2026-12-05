#include "test_harness.hpp"
#include "app_management.hpp"

namespace spinel_test {
void run_app_management_tests() {
    const auto root = fs::path(home_dir()) / "app-management-fixture";
    fs::create_directories(root);
    EXPECT(write_text_file((root / "ubuntu--fixture.meta").string(),
        "distro=ubuntu\npkg=fixture\ndesktops=fixture,fixture-settings\nsource=fixture.deb\n"));
    auto apps = registered_container_apps(root);
    EXPECT(apps.size() == 2);
    EXPECT(apps.at("spinel-ubuntu-fixture").package == "fixture");
    EXPECT(write_text_file((root / "fedora--rpm.meta").string(), "distro=fedora\npkg=rpm\ndesktops=fixture\n"));
    EXPECT(registered_container_apps(root).contains("spinel-fedora-fixture"));
    EXPECT(write_text_file((root / "ubuntu--other.meta").string(), "distro=ubuntu\npkg=other\ndesktops=fixture\n"));
    EXPECT(!registered_container_apps(root).contains("spinel-ubuntu-fixture"));
    fs::remove(root / "ubuntu--other.meta");
    EXPECT(write_text_file((root / "ubuntu--bad.meta").string(), "distro=ubuntu\npkg=--bad\ndesktops=bad\n"));
    EXPECT(write_text_file((root / "ubuntu--escape.meta").string(), "distro=ubuntu\npkg=escape\ndesktops=../../escape\n"));
    EXPECT(write_text_file((root / "ubuntu--duplicate.meta").string(), "distro=ubuntu\npkg=duplicate\npkg=changed\ndesktops=duplicate\n"));
    fs::create_symlink(root / "ubuntu--fixture.meta", root / "ubuntu--symlink.meta");
    EXPECT(registered_container_apps(root).size() == 3);

    const auto entries = root / "entries", fallback = root / "fallback";
    fs::create_directory(entries); fs::create_directory(fallback);
    EXPECT(write_text_file((entries / "spinel-ubuntu-org.vendor.App.desktop").string(), "[Desktop Entry]\nType=Application\nName=Fixture\nExec=fixture\n"));
    EXPECT(write_text_file((fallback / "spinel-ubuntu-settings.desktop").string(), "[Desktop Entry]\n"));
    auto paths = container_desktop_paths("ubuntu", "org.vendor.App,settings,../../escape,org.vendor.App,missing", {entries, fallback});
    EXPECT(paths.size() == 2);
    EXPECT(paths[0] == entries / "spinel-ubuntu-org.vendor.App.desktop");
    EXPECT(paths[1] == fallback / "spinel-ubuntu-settings.desktop");
    EXPECT(container_desktop_paths("unknown", "org.vendor.App", {entries}).empty());
    fs::create_symlink(root / "missing-target", entries / "spinel-ubuntu-settings.desktop");
    EXPECT(container_desktop_paths("ubuntu", "settings", {entries, fallback}).empty());
    fs::remove(entries / "spinel-ubuntu-settings.desktop");
    EXPECT(write_text_file((entries / "spinel-ubuntu-settings.desktop").string(), "[Desktop Entry]\nHidden=true\n"));
    EXPECT(container_desktop_paths("ubuntu", "settings", {entries, fallback}) ==
        std::vector<fs::path>{entries / "spinel-ubuntu-settings.desktop"});

    const auto registry = fs::path(g_get_user_data_dir()) / "spinelos/linux-pkgs";
    fs::create_directories(registry);
    fs::copy_file(root / "ubuntu--fixture.meta", registry / "ubuntu--fixture.meta");
    const auto bin = root / "bin"; fs::create_directory(bin);
    EXPECT(write_text_file((bin / "spinel-pkg").string(), R"PY(#!/usr/bin/python3
import sys
assert sys.argv[1:]==['uninstall','ubuntu','fixture'],sys.argv
print('fixture uninstall completed')
)PY"));
    fs::permissions(bin / "spinel-pkg", fs::perms::owner_all);
    const std::string path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", bin.c_str(), 1);
    AppState state;
    // The package is resolved from metadata; client-supplied package options are ignored.
    start_store_action(&state, "remove", "id=spinel-ubuntu-fixture\nbackend=container\npkg=--all");
    const auto deadline = g_get_monotonic_time() + 5000000;
    while (store_is_busy(&state) && g_get_monotonic_time() < deadline) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        g_usleep(1000);
    }
    auto result = store_task_snapshot(&state);
    EXPECT(result && !result->busy && result->exit_code == 0);
    EXPECT(result && result->log.find("fixture uninstall completed") != std::string::npos);
    shutdown_store_tasks(&state);
    AppState missing;
    start_store_action(&missing, "remove", "id=spinel-ubuntu-unregistered\nbackend=container\npkg=fixture");
    EXPECT(!store_is_busy(&missing) && !store_task_snapshot(&missing));
    setenv("PATH", path.c_str(), 1);
    fs::remove(registry / "ubuntu--fixture.meta");
    fs::remove_all(root);
}
}
