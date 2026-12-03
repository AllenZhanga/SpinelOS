#pragma once

#include <gio/gio.h>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace spinel::files {

std::string to_lower_copy(std::string s);
std::string format_size(std::uintmax_t bytes);
std::string format_time(std::time_t t);
std::string format_perms(std::filesystem::perms p);
bool is_archive_file(const std::filesystem::path &p);
std::string strip_archive_ext(const std::string &fname);
bool is_script_or_appimage(const std::filesystem::path &p);
bool is_image_file(const std::filesystem::path &p);
bool is_text_previewable_file(const std::filesystem::path &p);
std::string read_text_preview(const std::filesystem::path &p,
                              std::size_t max_bytes,
                              bool &out_truncated,
                              bool &out_is_binary);
std::string encode_drag_paths(const std::vector<std::filesystem::path> &paths);
std::vector<std::filesystem::path> decode_drag_paths(const std::string &payload);
bool is_same_or_subpath(const std::filesystem::path &candidate, const std::filesystem::path &base);
enum class TransferPhase { Scanning, Transferring, Finalizing, Cleaning, Complete, Cancelled, Failed };
struct TransferProgress {
    TransferPhase phase = TransferPhase::Scanning;
    std::uintmax_t bytes_done = 0, total_bytes = 0, items_done = 0, total_items = 0;
    std::filesystem::path current;
};
struct TransferOptions {
    GCancellable *cancellable = nullptr; // Borrowed for the duration of the call.
    std::function<void(const TransferProgress &)> progress; // Worker-thread callback.
};
bool move_or_copy_paths_to_dir(const std::vector<std::filesystem::path> &sources,
                               const std::filesystem::path &target_dir,
                               bool copy_mode,
                               std::vector<std::filesystem::path> &out_results,
                               std::string &out_error,
                               const TransferOptions &options = {});
std::string sanitize_app_slug(const std::string &raw);
std::string guess_friendly_app_name(const std::filesystem::path &target);
std::string sanitize_url_scheme(const std::string &raw);
std::vector<std::string> parse_url_schemes_input(const std::string &raw);
bool read_asar_entry_bytes(const std::filesystem::path &asar_path,
                           const std::vector<std::string> &candidate_keys,
                           size_t max_bytes,
                           std::string &matched_key,
                           std::string &out_bytes);
std::vector<std::string> detect_app_url_schemes(const std::filesystem::path &exe_path);
std::string format_desktop_exec_path(const std::filesystem::path &exe_path);
std::string build_user_desktop_entry_content(const std::filesystem::path &exe_path,
                                             const std::string &app_name,
                                             const std::string &icon,
                                             const std::string &schemes_raw,
                                             bool in_terminal);

struct DiskVolumeInfo {
    std::string name;
    std::filesystem::path mount_path;
    std::string device;
    std::string fs_type;
    bool is_system = false;
    bool removable = false;
    std::uintmax_t total_bytes = 0;
    std::uintmax_t free_bytes = 0;
    std::uintmax_t available_bytes = 0;
};

std::vector<DiskVolumeInfo> parse_mounts_text(const std::string &mounts_text);
std::vector<DiskVolumeInfo> list_disk_volumes();

struct FileBadge {
    const char *icon_name;
    const char *css_class;
};

FileBadge classify_path_badge(const std::filesystem::path &path, bool is_dir, bool is_exec);

}  // namespace spinel::files
