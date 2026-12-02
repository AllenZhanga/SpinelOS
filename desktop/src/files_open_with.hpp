#pragma once

#include <gtk/gtk.h>
#include <filesystem>
#include <functional>

namespace spinel::files {

void open_terminal_at(const std::filesystem::path &dir);
void execute_file_direct(GtkLabel *status_label, const std::filesystem::path &p);
void execute_file_in_terminal(const std::filesystem::path &p, bool force_bash);
int run_external_wine(const std::filesystem::path &path);
void open_files_item_action(GtkApplication *app,
                            GtkWindow *parent,
                            GtkLabel *status_label,
                            const std::filesystem::path &path,
                            bool choose_app,
                            std::function<void(const std::filesystem::path &)> on_navigate_dir);

}  // namespace spinel::files
