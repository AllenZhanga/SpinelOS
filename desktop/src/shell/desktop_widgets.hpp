#pragma once

#include <string>

struct NativeShellState;

namespace shell_internal {

void init_desktop_widgets(NativeShellState *ns);
void shutdown_desktop_widgets(NativeShellState *ns);
void reload_desktop_widgets(NativeShellState *ns);
std::string desktop_widgets_css(const NativeShellState *ns);

}  // namespace shell_internal
