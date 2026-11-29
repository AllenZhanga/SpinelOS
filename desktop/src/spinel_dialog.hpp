#pragma once

#include <gtk/gtk.h>

#include <functional>
#include <string>

struct SpinelThemeColors {
    std::string id;
    bool is_light = false;
    std::string fg = "#f1f5f9";
    std::string muted = "#94a3b8";
    std::string accent = "#38bdf8";

    bool operator==(const SpinelThemeColors &) const = default;
};

SpinelThemeColors spinel_load_theme_colors();
void spinel_sync_gtk_color_scheme(GdkDisplay *display, bool is_light);

enum class SpinelDialogTone {
    Normal,
    Primary,
    Danger,
};

struct SpinelDialogOptions {
    GtkWindow *parent = nullptr;
    std::string title;
    std::string detail;
    std::string cancel_label;
    std::string confirm_label = "确定";
    std::string icon_name;
    SpinelDialogTone confirm_tone = SpinelDialogTone::Primary;
    bool focus_cancel_by_default = false;
    std::function<void(bool confirmed)> on_done;
};

void spinel_show_dialog(SpinelDialogOptions opts);

void spinel_show_alert(GtkWindow *parent,
                       const std::string &title,
                       const std::string &detail,
                       const std::string &confirm_label = "确定");

void spinel_show_confirm(GtkWindow *parent,
                         const std::string &title,
                         const std::string &detail,
                         const std::string &confirm_label,
                         SpinelDialogTone tone,
                         std::function<void(bool confirmed)> on_done,
                         const std::string &icon_name = "",
                         const std::string &cancel_label = "取消");
