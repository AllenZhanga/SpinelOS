#pragma once

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace spinel::launcher {

struct InstantToolResult {
    std::string title;
    std::string subtitle;
    std::string copy_value;
    std::string hint;
};

struct LocalFileMatch {
    std::string name;
    std::filesystem::path path;
    bool is_dir = false;
    int score = 0;
};

/// Pure C++ instant evaluator for Alt+Space: math, hex/bin, unix timestamps, unit conversions, colors.
std::optional<InstantToolResult> evaluate_instant_tool(const std::string &raw_query);

/// Bounded, fast local file search under `home_root` skipping heavy build/VCS directories.
std::vector<LocalFileMatch> search_local_files(const std::string &raw_query,
                                               const std::filesystem::path &home_root,
                                               size_t max_results = 8,
                                               const std::atomic<bool> *cancel = nullptr);

}  // namespace spinel::launcher
