#pragma once
#include <gio/gio.h>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace spinel::files {
struct PathStatistics {
    std::uintmax_t bytes = 0, allocated = 0, files = 0, directories = 0, links = 0, other = 0, unreadable = 0;
    bool complete = false, cancelled = false;
    std::string error;
};
// Read-only census. No symlink traversal; hard-linked data is counted once.
// Directory count excludes the selected root. Callback runs on the caller's thread.
PathStatistics path_statistics(const std::filesystem::path &path, GCancellable *cancel = nullptr,
    const std::function<void(const PathStatistics &)> &progress = {});
}
