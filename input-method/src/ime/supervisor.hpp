#pragma once

#include <string>
#include <vector>

namespace spinel::ime {

// Runs the ordinary service as a child. Only failures after readiness are
// restarted; invalid configuration and deliberate clean exits stay stopped.
int supervise_service(const std::vector<std::string> &command, int ready_fd);

}  // namespace spinel::ime
