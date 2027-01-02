#pragma once

#include <string>

namespace spinel::shot {

/// Launch a lightweight borderless always-on-top floating pin window displaying `image_path`.
/// If `delete_temp_after_load` is true, `image_path` is removed once loaded into memory.
int run_pin_window(const std::string &image_path, bool delete_temp_after_load);

}  // namespace spinel::shot
