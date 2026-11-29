#include "files_ops.hpp"
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <memory>
#include <stdexcept>
#include <sys/stat.h>
#include <unordered_set>

namespace fs = std::filesystem;
namespace spinel::files {
namespace {
using Clock = std::chrono::steady_clock;
struct Cancelled : std::runtime_error { using std::runtime_error::runtime_error; };
struct Transfer {
    const TransferOptions &options;
    TransferProgress progress;
    Clock::time_point reported{};
    bool reported_bytes = false;
    bool cancelled() const { return options.cancellable && g_cancellable_is_cancelled(options.cancellable); }
    void report(bool force = false) {
        const auto now = Clock::now();
        if (options.progress && (force || now - reported >= std::chrono::milliseconds(100))) {
            reported = now;
            options.progress(progress);
        }
    }
    void check_cancel() const {
        if (cancelled()) throw Cancelled("操作已取消");
    }
};
std::runtime_error failure(const fs::path &path, const std::string &detail) {
    g_autofree char *name = g_filename_display_basename(path.c_str());
    return std::runtime_error(std::string(name) + "：" + detail);
}
[[noreturn]] void fail_gio(const fs::path &path, const GError *error) {
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) throw Cancelled("操作已取消");
    throw failure(path, error ? error->message : "文件操作失败");
}
fs::file_status read_status(const fs::path &path) {
    std::error_code ec;
    const auto result = fs::symlink_status(path, ec);
    if (ec) throw failure(path, ec.message());
    if (!fs::exists(result)) throw failure(path, "源文件已不存在");
    return result;
}
std::uintmax_t size(const fs::path &path) {
    std::error_code ec;
    auto result = fs::file_size(path, ec);
    if (ec) throw failure(path, ec.message());
    return result;
}
template<typename Visitor>
void children(const fs::path &dir, Visitor visitor) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec), end;
    if (ec) throw failure(dir, ec.message());
    while (it != end) {
        visitor(it->path());
        it.increment(ec);
        if (ec) throw failure(dir, ec.message());
    }
}
void measure(Transfer &task, const fs::path &path) {
    task.check_cancel();
    task.progress.current = path;
    const auto info = read_status(path);
    ++task.progress.total_items;
    if (fs::is_regular_file(info)) task.progress.total_bytes += size(path);
    task.report();
    if (fs::is_directory(info)) children(path, [&](const fs::path &child) { measure(task, child); });
    else if (!fs::is_regular_file(info) && !fs::is_symlink(info)) throw failure(path, "暂不支持复制此类型的文件");
}
bool same_filesystem(const fs::path &source, const fs::path &target) {
    struct stat a{}, b{};
    return lstat(source.c_str(), &a) == 0 && stat(target.c_str(), &b) == 0 && a.st_dev == b.st_dev;
}
fs::path destination(const fs::path &source, const fs::path &directory, int index) {
    if (!index) return directory / source.filename();
    const bool dir = fs::is_directory(read_status(source));
    const auto stem = dir ? source.filename().string() : source.stem().string();
    const auto ext = dir ? "" : source.extension().string();
    return directory / (stem + (index == 1 ? " (副本)" : " (副本 " + std::to_string(index) + ")") + ext);
}
// NO_FALLBACK keeps same-filesystem renames fast and publication cancellable
// only before commit. GIO's no-overwrite contract preserves existing targets.
bool rename_to_unique(const fs::path &item, const fs::path &original, const fs::path &directory,
                      GCancellable *cancel, fs::path &out) {
    g_autoptr(GFile) from = g_file_new_for_path(item.c_str());
    for (int index = 0; index < 10000; ++index) {
        out = destination(original, directory, index);
        g_autoptr(GFile) to = g_file_new_for_path(out.c_str());
        g_autoptr(GError) error = nullptr;
        const auto flags = static_cast<GFileCopyFlags>(G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE);
        if (g_file_move(from, to, flags, cancel, nullptr, nullptr, &error)) return true;
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS)) continue;
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)) return false;
        fail_gio(original, error);
    }
    throw failure(original, "同名副本过多，请更换目标目录");
}
void cleanup_tree(const fs::path &path) {
    std::error_code ec;
    const auto info = fs::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory) return;
    if (ec) throw failure(path, ec.message());
    if (!fs::exists(info)) return;
    if (fs::is_directory(info)) {
        fs::permissions(path, fs::perms::owner_all, fs::perm_options::add, ec);
        children(path, [&](const fs::path &child) { cleanup_tree(child); });
    }
    if (!fs::remove(path, ec) || ec) throw failure(path, "未能清理临时副本：" + ec.message());
}
struct CopiedSource { fs::path path; struct stat identity; };
void remove_copied_sources(const std::vector<CopiedSource> &sources) {
    for (const auto &source : sources) {
        struct stat current{};
        if (lstat(source.path.c_str(), &current) != 0) {
            if (errno == ENOENT) continue;
            throw failure(source.path, "目标已保存，但无法核对源文件，已保留源内容");
        }
        const auto &before = source.identity;
        const bool changed = current.st_dev != before.st_dev || current.st_ino != before.st_ino ||
            (current.st_mode & S_IFMT) != (before.st_mode & S_IFMT) ||
            (!S_ISDIR(before.st_mode) && (current.st_size != before.st_size ||
                current.st_mtim.tv_sec != before.st_mtim.tv_sec || current.st_mtim.tv_nsec != before.st_mtim.tv_nsec));
        if (changed) throw failure(source.path, "目标已保存，但源内容在移动期间发生变化，已保留变化后的源文件");
        std::error_code ec;
        // Remove only entries actually copied, children before parents. In
        // particular, a newly created child makes rmdir fail, never disappear.
        fs::remove(source.path, ec);
        if (ec) throw failure(source.path, "目标已保存，但源文件夹有新增内容或无法清理：" + ec.message());
    }
}
void copy_tree(Transfer &task, const fs::path &source, const fs::path &target, std::vector<CopiedSource> *copied) {
    task.check_cancel();
    task.progress.current = source;
    task.report();
    const auto info = read_status(source);
    struct stat identity{};
    if (copied && lstat(source.c_str(), &identity) != 0) throw failure(source, "无法读取源文件状态");
    g_autoptr(GFile) from = g_file_new_for_path(source.c_str());
    g_autoptr(GFile) to = g_file_new_for_path(target.c_str());
    g_autoptr(GError) error = nullptr;
    if (fs::is_directory(info)) {
        if (!g_file_make_directory(to, task.options.cancellable, &error)) fail_gio(source, error);
        children(source, [&](const fs::path &child) { copy_tree(task, child, target / child.filename(), copied); });
        // Apply read-only permissions only after writing all descendants.
        task.check_cancel();
        std::error_code ec;
        const auto modified = fs::last_write_time(source, ec);
        if (ec) throw failure(source, ec.message());
        fs::last_write_time(target, modified, ec);
        if (ec && ec != std::errc::operation_not_supported) throw failure(source, ec.message());
        fs::permissions(target, info.permissions(), ec);
        if (ec && ec != std::errc::operation_not_supported) throw failure(source, ec.message());
    } else {
        if (!fs::is_regular_file(info) && !fs::is_symlink(info)) throw failure(source, "暂不支持复制此类型的文件");
        struct CopyProgress { Transfer *task; std::uintmax_t baseline, reported = 0; } context{&task, task.progress.bytes_done};
        auto callback = +[](goffset current, goffset, gpointer data) {
            auto &c = *static_cast<CopyProgress *>(data);
            c.reported = std::max(c.reported, static_cast<std::uintmax_t>(std::max<goffset>(0, current)));
            c.task->progress.bytes_done = c.baseline + c.reported;
            c.task->progress.total_bytes = std::max(c.task->progress.total_bytes, c.task->progress.bytes_done);
            const bool first = !c.task->reported_bytes && c.task->progress.bytes_done > 0;
            c.task->reported_bytes |= first;
            c.task->report(first);
        };
        if (!g_file_copy(from, to, G_FILE_COPY_NOFOLLOW_SYMLINKS, task.options.cancellable, callback, &context, &error))
            fail_gio(source, error);
    }
    ++task.progress.items_done;
    if (copied) copied->push_back({source, identity});
    task.progress.total_items = std::max(task.progress.total_items, task.progress.items_done);
    task.report();
}
}
bool move_or_copy_paths_to_dir(const std::vector<fs::path> &sources, const fs::path &target_dir, bool copy_mode,
                               std::vector<fs::path> &out_results, std::string &out_error,
                               const TransferOptions &options) {
    out_results.clear(); out_error.clear();
    Transfer task{options, {}, {}};
    fs::path staging;
    try {
        std::error_code ec;
        if (target_dir.empty() || !fs::is_directory(target_dir, ec)) throw std::runtime_error("目标文件夹不存在");
        const auto target = fs::canonical(target_dir);
        struct Source { fs::path path; bool fast; };
        std::vector<Source> roots;
        std::unordered_set<std::string> selected, directories;
        for (const auto &raw : sources) {
            if (raw.empty()) continue;
            auto path = fs::absolute(raw).lexically_normal();
            if (path.filename().empty()) path = path.parent_path();
            if (!selected.insert(path.string()).second) continue;
            const auto info = read_status(path);
            if (path.filename().empty()) throw std::runtime_error("不能复制或移动文件系统根目录");
            if (fs::is_directory(info)) {
                if (is_same_or_subpath(target, path)) throw std::runtime_error("不能将文件夹移动或复制到其自身或子目录中");
            }
            if (!copy_mode && fs::canonical(path.parent_path()) == target) continue;
            if (fs::is_directory(info)) directories.insert(path.string());
            roots.push_back({path, !copy_mode && same_filesystem(path, target)});
        }
        // A selection can contain a directory and one of its descendants.
        std::erase_if(roots, [&](const Source &source) {
            auto parent = source.path.parent_path();
            while (!parent.empty() && parent != parent.parent_path()) {
                if (directories.contains(parent.string())) return true;
                parent = parent.parent_path();
            }
            return false;
        });
        task.progress.phase = TransferPhase::Scanning; task.report(true);
        for (const auto &root : roots) {
            if (root.fast) ++task.progress.total_items;
            else measure(task, root.path);
        }
        task.progress.phase = TransferPhase::Transferring; task.report(true);
        for (const auto &root : roots) {
            task.check_cancel(); task.progress.current = root.path; task.report(true);
            fs::path published;
            if (root.fast) {
                if (rename_to_unique(root.path, root.path, target, options.cancellable, published)) {
                    ++task.progress.items_done; out_results.push_back(published); task.report(true); continue;
                }
                --task.progress.total_items;
                task.progress.phase = TransferPhase::Scanning;
                measure(task, root.path);
                task.progress.phase = TransferPhase::Transferring; task.report(true);
            }
            auto name = (target / ".spinel-transfer-XXXXXX").string();
            if (!g_mkdtemp_full(name.data(), 0700)) throw std::runtime_error("无法在目标目录创建临时副本");
            staging = name;
            const auto item = staging / "item";
            std::vector<CopiedSource> copied;
            copy_tree(task, root.path, item, copy_mode ? nullptr : &copied);
            task.check_cancel();
            task.progress.phase = TransferPhase::Finalizing; task.report(true);
            // After publication the destination is complete; finish removing
            // the source of this move before accepting another cancellation.
            if (!rename_to_unique(item, root.path, target, nullptr, published)) throw failure(root.path, "无法提交复制结果");
            out_results.push_back(published);
            if (!copy_mode) remove_copied_sources(copied);
            cleanup_tree(staging); staging.clear();
            task.progress.phase = TransferPhase::Transferring; task.report(true);
        }
        task.progress.phase = TransferPhase::Complete;
        task.progress.total_bytes = task.progress.bytes_done;
        task.progress.total_items = task.progress.items_done;
        task.report(true);
        return true;
    } catch (const std::exception &error) {
        out_error = error.what();
        bool cleanup_failed = false;
        if (!staging.empty()) {
            task.progress.phase = TransferPhase::Cleaning; task.report(true);
            try { cleanup_tree(staging); }
            catch (const std::exception &cleanup) {
                cleanup_failed = true;
                out_error += "；清理临时副本失败（" + staging.string() + "）：" + cleanup.what();
            }
        }
        task.progress.phase = dynamic_cast<const Cancelled *>(&error) && !cleanup_failed ? TransferPhase::Cancelled : TransferPhase::Failed;
        task.report(true);
        return false;
    }
}
}
