#pragma once

#include <gtk/gtk.h>

struct AppState;

namespace dual_boot {
void probe_windows(GtkWidget *item);
void confirm_windows(AppState *state);
}  // namespace dual_boot
