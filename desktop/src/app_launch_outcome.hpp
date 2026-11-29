#pragma once
#include "common.hpp"
#include <cstddef>

// Narrow adapters for verified application-specific single-instance exits.
// Empty when the command/profile or the pre-existing instance is unknown.
SpawnExitCheck capture_app_handoff(const std::vector<std::string> &args, std::size_t program_index = 0);
