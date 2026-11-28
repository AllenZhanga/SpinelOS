#pragma once

#include <string>
#include <vector>
#include <filesystem>

namespace spinel::ime {

inline constexpr int temporary_start_failure = 75;
struct SupervisorOptions {
    std::filesystem::path log_file;
    bool notify_failure = false;
};

// Restart crashes and explicitly temporary initialization failures with bounded
// backoff. Invalid configuration, unavailable protocols and clean exits stop.
int supervise_service(const std::vector<std::string> &command, int ready_fd,
                      const SupervisorOptions &options = {});

}  // namespace spinel::ime
