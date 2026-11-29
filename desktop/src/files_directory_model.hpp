#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include <ctime>

namespace spinel::files {
struct DirItem {
    std::string name;
    std::filesystem::path path;
    bool is_dir = false;
    bool is_symlink = false;
    bool is_exec = false;
    std::uintmax_t size = 0;
    std::time_t mtime = 0;
};

// Shared by all directory views. Cancellation returns no partial listing.
std::vector<DirItem> scan_dir_posix(const std::filesystem::path &directory,
    std::string *error = nullptr, std::function<bool()> cancelled = {});
}
