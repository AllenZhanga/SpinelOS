#include "path_statistics.hpp"
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cerrno>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

namespace spinel::files {
PathStatistics path_statistics(const std::filesystem::path &path, GCancellable *cancel,
                               const std::function<void(const PathStatistics &)> &progress) {
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;
    PathStatistics result;
    Clock::time_point reported{};
    auto report = [&](bool force = false) {
        if (progress && (force || Clock::now() - reported >= std::chrono::milliseconds(100))) {
            reported = Clock::now(); progress(result);
        }
    };
    auto stopped = [&] { return cancel && g_cancellable_is_cancelled(cancel); };
    auto failure = [&](const fs::path &entry, int code) {
        ++result.unreadable;
        g_autofree char *name = g_filename_display_name(entry.c_str());
        result.error = std::string(name) + "：" + g_strerror(code);
    };
    using Identity = std::pair<dev_t, ino_t>;
    std::set<Identity> directories, hardlinks;
    std::vector<fs::path> pending;
    auto inspect = [&](const fs::path &entry, bool root) {
        struct stat info{};
        if (lstat(entry.c_str(), &info) != 0) { failure(entry, errno); return; }
        const bool directory = S_ISDIR(info.st_mode);
        if (directory) {
            if (!root) ++result.directories;
            if (!directories.insert({info.st_dev, info.st_ino}).second) return;
            pending.push_back(entry);
        } else if (S_ISREG(info.st_mode)) ++result.files;
        else if (S_ISLNK(info.st_mode)) ++result.links;
        else ++result.other;
        if (!directory && info.st_nlink > 1 && !hardlinks.insert({info.st_dev, info.st_ino}).second) return;
        if (S_ISREG(info.st_mode) || S_ISLNK(info.st_mode)) result.bytes += std::max<off_t>(0, info.st_size);
        result.allocated += static_cast<std::uintmax_t>(std::max<blkcnt_t>(0, info.st_blocks)) * 512;
    };
    report(true);
    if (!stopped()) inspect(path, true);
    while (!pending.empty() && !stopped()) {
        fs::path directory = std::move(pending.back()); pending.pop_back();
        const int fd = open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
        if (fd < 0) { failure(directory, errno); report(); continue; }
        auto *opened = fdopendir(fd);
        if (!opened) { const int code = errno; close(fd); failure(directory, code); report(); continue; }
        auto close_directory = +[](DIR *value) { closedir(value); };
        std::unique_ptr<DIR, decltype(close_directory)> entries(opened, close_directory);
        if (!entries) { failure(directory, errno); report(); continue; }
        while (!stopped()) {
            errno = 0;
            auto *entry = readdir(entries.get());
            if (!entry) { if (errno) failure(directory, errno); break; }
            if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, "..")) continue;
            inspect(directory / entry->d_name, false); report();
        }
        report();
    }
    result.cancelled = stopped(); result.complete = !result.cancelled;
    report(true);
    return result;
}
}
