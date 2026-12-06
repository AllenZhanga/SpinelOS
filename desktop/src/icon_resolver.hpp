#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace spinel::icons {

struct WindowsLinkInfo {
    std::filesystem::path target_path;
    std::filesystem::path working_dir;
    std::filesystem::path icon_source;
    int icon_index = 0;
    std::string wm_class;
};

/// Resolve an icon name or path across XDG/Flatpak/hicolor/Adwaita/pixmaps and GtkIconTheme.
/// Converts .ico/.exe/.dll paths to cached PNGs. Never permanently caches negative misses.
std::string resolve_icon_path(const std::string &icon_raw, const std::string &extra_theme_dir = "");

/// Clear the in-memory resolved icon path cache (e.g. on desktop refresh / app install).
void invalidate_icon_cache();

/// Resolve the best cover image (600x900 / capsule / header) for a Steam AppID.
std::string resolve_steam_game_cover(const std::string &appid,
                                     const std::vector<std::filesystem::path> &steam_roots = {});

/// Resolve the best square/app icon for a Steam AppID (hicolor >=48px -> librarycache client icon -> hicolor <=32px -> cover).
std::string resolve_steam_game_icon(const std::string &appid,
                                    const std::vector<std::filesystem::path> &steam_roots = {});

/// Parse a Windows .lnk (MS-SHLLINK) shortcut and resolve target, working_dir, icon_source within drive_c.
WindowsLinkInfo parse_windows_lnk(const std::filesystem::path &lnk_path,
                                  const std::filesystem::path &drive_c);

/// Parse a Windows DisplayIcon spec (e.g. `"C:\App\app.exe",0` or `C:\App\app.ico`) within drive_c.
bool parse_windows_icon_spec(const std::string &spec,
                               const std::filesystem::path &drive_c,
                               std::filesystem::path &out_path,
                               int &out_index);

/// Extract an icon from a .ico, PE32/PE32+ .exe/.dll, or pass through .png/.svg as a cached PNG path.
std::string extract_windows_icon(const std::filesystem::path &source_path, int icon_index = 0);

/// Resolve and extract the icon for a Windows .lnk shortcut within drive_c.
std::string resolve_windows_lnk_icon(const std::filesystem::path &lnk_path,
                                     const std::filesystem::path &drive_c,
                                     WindowsLinkInfo *out_info = nullptr);

/// Resolve a nearby icon for a native/portable/Electron/Windows executable (including AppDir and app.asar).
std::string resolve_executable_nearby_icon(const std::filesystem::path &exe_path,
                                           const std::string &slug = "");

}  // namespace spinel::icons
