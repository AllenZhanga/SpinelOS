#pragma once
#include <gtk/gtk.h>
#include <filesystem>
namespace spinel::files {
void show_file_properties(GtkApplication *app, GtkWindow *parent, const std::filesystem::path &path);
}
