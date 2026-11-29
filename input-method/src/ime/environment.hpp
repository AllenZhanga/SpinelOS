#pragma once
#include <iosfwd>

namespace spinel::ime {
// Registry inspection only: does not register an input method or grab keys.
int check_environment(std::ostream &output);
}
