#pragma once

#include <gtk/gtk.h>
#include <cstdint>
#include <string>
#include <vector>

struct XembedTrayItem {
    uint32_t window = 0;
    uint64_t token = 0;
    std::string title;
    int width = 0, height = 0;
    std::vector<uint32_t> pixels; // Native Cairo ARGB32, premultiplied.
};

// Main-loop-only XEmbed host. Never takes an existing tray selection or changes
// a Wine prefix. Save sets return clients to X11 when the host exits or crashes.
void init_xembed_tray(void (*changed)(void *), void *data);
void shutdown_xembed_tray();
std::vector<XembedTrayItem> list_xembed_tray_items();
void append_xembed_tray_box(GtkWidget *box, int icon_px = 16);
bool activate_xembed_tray_item(uint32_t window, uint64_t token, unsigned button,
                              int root_x, int root_y, uint32_t time = 0);
