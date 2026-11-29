#pragma once
#include "files_ops.hpp"
#include <gtk/gtk.h>

namespace spinel::files {
struct TransferResult {
    bool ok = false, cancelled = false;
    std::vector<std::filesystem::path> results;
    std::string error;
};
// One active transfer, matching the file manager's existing task policy.
// The progress window keeps the application alive if the folder is closed.
bool start_files_transfer(GtkApplication *app, GtkWindow *parent,
                          std::vector<std::filesystem::path> sources,
                          std::filesystem::path target, bool copy,
                          std::function<void(const TransferResult &)> finished);
}
