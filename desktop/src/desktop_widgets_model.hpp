#pragma once

#include <string>
#include <vector>

namespace spinel::widgets {

struct DesktopWidgetSpec {
    std::string id;
    std::string kind = "sticky_note";  // system_hud | live_clock | clock_countdown | net_speed | agent_radar | checklist | sticky_note | command_watch | drop_tool
    std::string title;
    std::string subtitle;
    std::string content;
    std::string command;
    int duration_sec = 1500;
    int x = -1;
    int y = -1;
    int width = 264;
    std::string accent = "#38bdf8";
};

std::string desktop_widgets_config_path();
bool is_allowed_widget_kind(const std::string &kind);
bool is_safe_widget_watch_command(const std::string &cmd, std::vector<std::string> &out_argv);

std::vector<DesktopWidgetSpec> load_desktop_widgets(const std::string &path_override = "");
bool save_desktop_widgets(const std::vector<DesktopWidgetSpec> &widgets, const std::string &path_override = "");
bool upsert_desktop_widget(const DesktopWidgetSpec &spec, const std::string &path_override = "");
bool remove_desktop_widget(const std::string &id, const std::string &path_override = "");
bool clear_desktop_widgets(const std::string &path_override = "");

DesktopWidgetSpec forge_widget_from_natural_language(const std::string &prompt);
DesktopWidgetSpec make_preset_widget(const std::string &kind);

}  // namespace spinel::widgets
