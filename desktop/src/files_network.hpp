#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace spinel::files {

struct NetworkBookmark {
    std::string label;
    std::string uri;
};

struct GvfsMountInfo {
    std::string label;
    std::string uri;
    std::filesystem::path mount_path;
    std::string protocol;  // "smb", "sftp", "dav", "nfs", etc.
};

bool is_supported_network_uri(const std::string &uri);
std::string normalize_network_uri(const std::string &raw);
std::string derive_network_label(const std::string &uri);
std::optional<GvfsMountInfo> parse_gvfs_mount_entry(const std::filesystem::path &entry_path);
std::vector<GvfsMountInfo> scan_active_gvfs_mounts(const std::filesystem::path &gvfs_dir = {});

std::filesystem::path network_bookmarks_file();
std::vector<NetworkBookmark> load_network_bookmarks(const std::filesystem::path &file = {});
bool save_network_bookmarks(const std::vector<NetworkBookmark> &items,
                            const std::filesystem::path &file = {});
bool upsert_network_bookmark(const std::string &label,
                             const std::string &uri,
                             const std::filesystem::path &file = {});
bool remove_network_bookmark(const std::string &uri,
                             const std::filesystem::path &file = {});

}  // namespace spinel::files
