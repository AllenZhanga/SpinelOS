#pragma once
#include <gtk/gtk.h>
#include <filesystem>

void show_windows_runtime_dialog(GtkWindow *parent, const std::filesystem::path &target, bool run_after = false);
int run_windows_runtime_dialog(const std::filesystem::path &target, bool run_after);
