#include "files_clipboard.hpp"
#include <algorithm>
#include <unordered_set>

namespace spinel::files {
namespace {
constexpr const char *copied_files = "x-special/gnome-copied-files";
constexpr const char *uri_list = "text/uri-list";
constexpr size_t max_payload = 8 * 1024 * 1024;

GdkContentProvider *bytes_provider(const char *mime, const std::string &text) {
    g_autoptr(GBytes) bytes = g_bytes_new(text.data(), text.size());
    return gdk_content_provider_new_for_bytes(mime, bytes);
}

struct Read {
    GdkClipboard *clipboard;
    GCancellable *cancel;
    GInputStream *stream = nullptr;
    guint timeout = 0;
    gulong changed = 0;
    std::string mime, data;
    ClipboardFiles files;
    std::function<void(ClipboardFiles, std::string)> done;
    ~Read() {
        if (timeout) g_source_remove(timeout);
        if (changed) g_signal_handler_disconnect(clipboard, changed);
        g_clear_object(&stream);
        g_object_unref(cancel);
        g_object_unref(clipboard);
    }
};

void finish(Read *read, std::string error) {
    auto done = std::move(read->done);
    auto files = std::move(read->files);
    delete read;
    done(std::move(files), std::move(error));
}

void read_chunk(Read *read) {
    g_input_stream_read_bytes_async(read->stream, 65536, G_PRIORITY_DEFAULT, read->cancel,
        +[](GObject *object, GAsyncResult *result, gpointer data) {
            auto *read = static_cast<Read *>(data);
            g_autoptr(GError) error = nullptr;
            g_autoptr(GBytes) bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(object), result, &error);
            if (!bytes) { finish(read, error->message); return; }
            gsize size = 0;
            const auto *buffer = static_cast<const char *>(g_bytes_get_data(bytes, &size));
            if (!size) {
                std::string message;
                auto files = parse_files_clipboard(read->mime, read->data, message);
                files.owner = std::move(read->files.owner);
                read->files = std::move(files);
                finish(read, std::move(message));
            } else if (read->data.size() + size > max_payload) {
                finish(read, "剪贴板文件列表过大。");
            } else {
                read->data.append(buffer, size);
                read_chunk(read);
            }
        }, read);
}
} // namespace

bool set_files_clipboard(GdkClipboard *clipboard, const std::vector<std::filesystem::path> &paths, bool cut) {
    if (!clipboard || paths.empty()) return false;
    std::string uris;
    GSList *files = nullptr;
    for (const auto &path : paths) {
        if (!path.is_absolute()) { g_slist_free_full(files, g_object_unref); return false; }
        g_autofree char *uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
        if (!uri) { g_slist_free_full(files, g_object_unref); return false; }
        if (uris.size() + std::char_traits<char>::length(uri) + 7 > max_payload) {
            g_slist_free_full(files, g_object_unref);
            return false;
        }
        uris += std::string(uri) + "\r\n";
        files = g_slist_prepend(files, g_file_new_for_path(path.c_str()));
    }
    files = g_slist_reverse(files);
    GdkFileList *list = gdk_file_list_new_from_list(files);
    g_slist_free_full(files, g_object_unref);
    GdkContentProvider *providers[] = {
        bytes_provider(uri_list, uris),
        bytes_provider(copied_files, std::string(cut ? "cut\n" : "copy\n") + uris),
        gdk_content_provider_new_typed(GDK_TYPE_FILE_LIST, list),
    };
    g_boxed_free(GDK_TYPE_FILE_LIST, list);
    g_autoptr(GdkContentProvider) provider = gdk_content_provider_new_union(providers, G_N_ELEMENTS(providers));
    return gdk_clipboard_set_content(clipboard, provider);
}

bool clipboard_has_files(GdkClipboard *clipboard) {
    if (!clipboard) return false;
    auto *formats = gdk_clipboard_get_formats(clipboard);
    return gdk_content_formats_contain_mime_type(formats, uri_list) ||
           gdk_content_formats_contain_mime_type(formats, copied_files);
}

ClipboardFiles parse_files_clipboard(const std::string &mime, const std::string &data, std::string &error) {
    error.clear();
    ClipboardFiles result;
    auto invalid = [&]() { error = "剪贴板包含无效或不支持的文件地址。"; return ClipboardFiles{}; };
    if (data.size() > max_payload || data.find('\0') != std::string::npos) return invalid();
    std::string uris = data;
    if (mime == copied_files) {
        auto newline = data.find('\n');
        auto operation = data.substr(0, newline);
        if (operation.ends_with('\r')) operation.pop_back();
        if (newline == std::string::npos || (operation != "copy" && operation != "cut")) return invalid();
        result.cut = operation == "cut";
        uris = data.substr(newline + 1);
    } else if (mime != uri_list) return invalid();
    g_auto(GStrv) entries = g_uri_list_extract_uris(uris.c_str());
    std::unordered_set<std::string> seen;
    for (size_t i = 0; entries[i]; ++i) {
        g_autofree char *host = nullptr;
        g_autofree char *path = g_filename_from_uri(entries[i], &host, nullptr);
        if (!path || (host && *host && g_ascii_strcasecmp(host, "localhost") != 0) ||
            !std::filesystem::path(path).is_absolute()) return invalid();
        if (seen.insert(path).second) result.paths.emplace_back(path);
    }
    if (result.paths.empty()) return invalid();
    return result;
}

void read_files_clipboard(GdkClipboard *clipboard, GCancellable *cancel,
                         std::function<void(ClipboardFiles, std::string)> done) {
    auto *read = new Read{GDK_CLIPBOARD(g_object_ref(clipboard)),
        cancel ? G_CANCELLABLE(g_object_ref(cancel)) : g_cancellable_new(), nullptr, 0, 0, {}, {}, {}, std::move(done)};
    if (auto *owner = gdk_clipboard_get_content(clipboard))
        read->files.owner = {GDK_CONTENT_PROVIDER(g_object_ref(owner)), g_object_unref};
    read->changed = g_signal_connect_swapped(clipboard, "changed", G_CALLBACK(g_cancellable_cancel), read->cancel);
    read->timeout = g_timeout_add_seconds(5, +[](gpointer data) -> gboolean {
        auto *read = static_cast<Read *>(data);
        read->timeout = 0;
        g_cancellable_cancel(read->cancel);
        return G_SOURCE_REMOVE;
    }, read);
    static const char *types[] = {copied_files, uri_list, nullptr};
    gdk_clipboard_read_async(clipboard, types, G_PRIORITY_DEFAULT, read->cancel,
        +[](GObject *object, GAsyncResult *result, gpointer data) {
            auto *read = static_cast<Read *>(data);
            const char *mime = nullptr;
            g_autoptr(GError) error = nullptr;
            read->stream = gdk_clipboard_read_finish(GDK_CLIPBOARD(object), result, &mime, &error);
            if (!read->stream) { finish(read, error->message); return; }
            read->mime = mime;
            read_chunk(read);
        }, read);
}

void finish_clipboard_cut(GdkClipboard *clipboard, const ClipboardFiles &files, bool succeeded) {
    if (!files.cut || !files.owner || gdk_clipboard_get_content(clipboard) != files.owner.get()) return;
    auto remaining = files.paths;
    if (succeeded) remaining.clear();
    else std::erase_if(remaining, [](const std::filesystem::path &path) {
            std::error_code error;
            return std::filesystem::symlink_status(path, error).type() == std::filesystem::file_type::not_found;
        });
    if (remaining.empty()) gdk_clipboard_set_content(clipboard, nullptr);
    else if (remaining != files.paths) set_files_clipboard(clipboard, remaining, true);
}
} // namespace spinel::files
