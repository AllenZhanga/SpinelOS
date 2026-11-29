#include "files_transfer_window.hpp"
#include "windows_runtime_window.hpp"
#include "wine_launcher.hpp"
#include "common.hpp"
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
namespace fs = std::filesystem;
int failures = 0;
#define CHECK(v) do { if (!(v)) { std::cerr << "FAIL " << __LINE__ << ": " #v "\n"; ++failures; } } while (0)
void write(const fs::path &path, const std::string &value) { std::ofstream(path) << value; }
template<class Predicate> bool until(Predicate predicate, int milliseconds = 3000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!predicate() && std::chrono::steady_clock::now() < end) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
}
GtkWindow *transfer(GtkApplication *app) {
    for (auto *it = gtk_application_get_windows(app); it; it = it->next)
        if (g_strcmp0(gtk_window_get_title(GTK_WINDOW(it->data)), "复制文件") == 0) return GTK_WINDOW(it->data);
    return nullptr;
}
GtkWidget *button(GtkWidget *widget, const char *name) {
    if (GTK_IS_BUTTON(widget) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(widget)), name) == 0) return widget;
    for (auto *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child))
        if (auto *found = button(child, name)) return found;
    return nullptr;
}
int main(int argc, char **argv) {
    if (argc != 2 || !g_getenv("SPINEL_TEST_ISOLATED")) return 2;
    const fs::path root(argv[1]);
    gtk_init();
    g_autoptr(GtkApplication) app = gtk_application_new("org.spinelos.TaskTests", G_APPLICATION_NON_UNIQUE);
    if (!g_application_register(G_APPLICATION(app), nullptr, nullptr)) return 2;
    auto *parent = GTK_WINDOW(gtk_application_window_new(app)); gtk_window_present(parent);
    fs::create_directories(root / "target"); write(root / "source", "private transfer data");
    for (int scenario = 0; scenario < 4; ++scenario) {
        bool done = false; unsigned callbacks = 0;
        CHECK(spinel::files::start_files_transfer(app, parent, {root / "source"}, root / "target", true,
            [&](const spinel::files::TransferResult &result) {
                ++callbacks; done = true;
                if (scenario == 3) CHECK(result.ok);
                if (scenario == 2) if (auto *window = transfer(app)) gtk_window_destroy(window);
            }));
        auto *window = transfer(app); CHECK(window != nullptr);
        if (scenario == 1) gtk_window_present(window);
        if (scenario < 2) gtk_window_destroy(window);
        if (scenario == 3) { gtk_window_destroy(parent); parent = nullptr; }
        CHECK(until([&] { return done; })); CHECK(callbacks == 1);
        CHECK(!transfer(app));
        for (const auto &entry : fs::directory_iterator(root / "target"))
            CHECK(!entry.path().filename().string().starts_with(".spinel-transfer-"));
    }
    parent = GTK_WINDOW(gtk_application_window_new(app)); gtk_window_present(parent);
    // Shell/Dock discovery must not synchronously query Python just to find
    // installer-created links. The fixture rejects unexpected helper calls.
    write(root / "mode", "ready");
    fs::create_directories(root / "config/spinelos/windows-apps");
    const auto menu = root / "data/spinelos/windows/apps" / std::string(64, 'f') /
        "drive_c/ProgramData/Microsoft/Windows/Start Menu/Programs";
    fs::create_directories(menu); write(menu / "fixture.lnk", "private shortcut");
    GError *catalog_error = nullptr;
    auto shortcuts = list_wine_shortcuts(nullptr, &catalog_error);
    CHECK(!catalog_error && !shortcuts.empty() && !fs::exists(root / "query.pid"));
    write(root / "mode", "badlist");
    CHECK(windows_runtime_profiles(nullptr, &catalog_error).empty() && catalog_error);
    g_clear_error(&catalog_error);
    bool failed = false;
    CHECK(spinel::files::start_files_transfer(app, parent, {root / "missing"}, root / "target", true,
        [&](const spinel::files::TransferResult &result) { CHECK(!result.ok); failed = true; }));
    CHECK(until([&] { return failed; }));
    CHECK(transfer(app) && gtk_widget_get_visible(GTK_WIDGET(transfer(app))));
    if (auto *window = transfer(app)) gtk_window_destroy(window);
    write(root / "mode", "slow"); std::string output; GError *error = nullptr;
    const auto start = std::chrono::steady_clock::now();
    CHECK(!windows_runtime_command({"status"}, output, &error, nullptr, 100));
    CHECK(g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)); g_clear_error(&error);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    if (fs::exists(root / "query.pid")) {
        int timed_out_pid = 0; std::ifstream(root / "query.pid") >> timed_out_pid;
        CHECK(until([&] { return timed_out_pid > 0 && kill(timed_out_pid, 0) != 0; }));
    }
    write(root / "mode", "delay"); unsigned beats = 0; bool queried = false;
    guint pulse = g_timeout_add(10, +[](gpointer data) -> gboolean { ++*static_cast<unsigned *>(data); return G_SOURCE_CONTINUE; }, &beats);
    query_windows_profile(parent, root / "app.exe", [&](GtkWindow *, const WindowsRuntimeProfile *profile, const GError *error) {
        CHECK(!error && profile && profile->engine == "ge"); CHECK(beats >= 10); queried = true;
    });
    CHECK(until([&] { return queried; })); g_source_remove(pulse);
    for (bool present : {false, true}) {
        write(root / "mode", "slow"); fs::remove(root / "query.pid"); bool cancelled_callback = false;
        auto *closing = GTK_WINDOW(gtk_application_window_new(app));
        if (present) gtk_window_present(closing);
        query_windows_profile(closing, root / "app.exe", [&](GtkWindow *, const WindowsRuntimeProfile *, const GError *) { cancelled_callback = true; });
        CHECK(until([&] { return fs::exists(root / "query.pid"); }));
        int pid = 0; std::ifstream(root / "query.pid") >> pid; CHECK(pid > 0);
        gtk_window_destroy(closing);
        CHECK(until([&] { return pid > 0 && kill(pid, 0) != 0; })); CHECK(!cancelled_callback);
    }
    write(root / "mode", "error"); show_windows_runtime_dialog(parent, root / "app.exe");
    GtkWindow *dialog = nullptr;
    for (auto *it = gtk_application_get_windows(app); it; it = it->next)
        if (g_strcmp0(gtk_window_get_title(GTK_WINDOW(it->data)), "Windows 兼容设置") == 0) dialog = GTK_WINDOW(it->data);
    CHECK(dialog != nullptr);
    CHECK(until([&] { return dialog && button(GTK_WIDGET(dialog), "重试读取"); }));
    write(root / "mode", "ready");
    if (dialog) if (auto *retry = button(GTK_WIDGET(dialog), "重试读取")) g_signal_emit_by_name(retry, "clicked");
    CHECK(until([&] { auto *apply = dialog ? button(GTK_WIDGET(dialog), "准备并保存") : nullptr; return apply && gtk_widget_get_sensitive(apply); }));
    if (dialog) gtk_window_destroy(dialog);
    gtk_window_destroy(parent);
    wait_all_async_tasks(2000);
    if (!failures) std::cout << "PASS early/realized/reentrant destruction, parent-close transfer, query heartbeat/deadline/cancel and retry\n";
    return failures ? 1 : 0;
}
