#pragma once
#include <gtk/gtk.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace spinel::files {
struct ClipboardFiles {
    std::vector<std::filesystem::path> paths;
    bool cut = false;
    // Identity is retained only for a local owner. Never clear another
    // application's clipboard after an asynchronous transfer finishes.
    std::shared_ptr<GdkContentProvider> owner;
};
bool set_files_clipboard(GdkClipboard *, const std::vector<std::filesystem::path> &, bool cut);
bool clipboard_has_files(GdkClipboard *);
ClipboardFiles parse_files_clipboard(const std::string &mime, const std::string &data, std::string &error);
void read_files_clipboard(GdkClipboard *, GCancellable *, std::function<void(ClipboardFiles, std::string)>);
void finish_clipboard_cut(GdkClipboard *, const ClipboardFiles &, bool succeeded = false);
} // namespace spinel::files
