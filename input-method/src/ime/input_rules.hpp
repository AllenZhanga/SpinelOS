#pragma once

#include "session.hpp"
#include <cstdint>
#include <string>

namespace spinel::ime {

// Shared conversion policy. Transport ordering, focus and privacy remain with
// each protocol frontend; these functions do not perform I/O or publish text.
Key composition_key(std::uint32_t symbol, std::uint32_t character, bool composing);
std::string chinese_punctuation(std::uint32_t character, bool decimal_point,
                               bool &single_quote, bool &double_quote);

}  // namespace spinel::ime
