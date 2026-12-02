#pragma once

#include <gtk/gtk.h>
#include <filesystem>
#include <functional>

namespace spinel::files {

struct QuickLookState {
    GtkWindow *win = nullptr;
    std::filesystem::path path;
};

void close_quick_look(QuickLookState &state);
void open_quick_look(QuickLookState &state,
                     GtkWindow *parent,
                     GtkLabel *status_label,
                     const std::filesystem::path &p,
                     std::function<void(const std::filesystem::path &)> on_open);

}  // namespace spinel::files
