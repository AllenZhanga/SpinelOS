#pragma once

#include "shell/shell_internal.hpp"

namespace shell_internal {

void build_clipboard_overlay(GtkApplication *app, NativeShellState *ns);
void set_clipboard_overlay_visible(NativeShellState *ns, bool visible);

}  // namespace shell_internal
