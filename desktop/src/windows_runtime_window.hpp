#pragma once
#include <gtk/gtk.h>
#include <filesystem>
#include <functional>
#include "windows_runtime.hpp"

void query_windows_profile(GtkWindow *window, const std::filesystem::path &target,
    std::function<void(GtkWindow *, const WindowsRuntimeProfile *, const GError *)> done);
void run_windows_action(GtkWindow *window,
    std::function<GSubprocess *(GCancellable *, GError **)> work,
    std::function<void(GtkWindow *, GSubprocess *, const GError *)> done);

void show_windows_runtime_dialog(GtkWindow *parent, const std::filesystem::path &target, bool run_after = false);
int run_windows_runtime_dialog(const std::filesystem::path &target, bool run_after);
