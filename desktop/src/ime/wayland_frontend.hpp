#pragma once

#include "decoder.hpp"
#include <cstdint>

namespace spinel::ime {

struct WaylandOptions {
    std::size_t page_size = 7;
    bool chinese = true;
    bool shift_switch = true;
    bool learning = true;
    unsigned exit_after_ms = 0;
};

int run_wayland(const Dictionary &dictionary, UserDictionary *personal, const WaylandOptions &options);

}  // namespace spinel::ime
