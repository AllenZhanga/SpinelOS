#include "runtime_support.hpp"

#include <gio/gio.h>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace spinel::ime {
namespace {
int open_log(const fs::path &path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat status{};
    if (fd < 0 || fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_nlink != 1 || fchmod(fd, 0600) != 0) {
        if (fd >= 0) close(fd);
        throw std::runtime_error("cannot open regular input session log");
    }
    return fd;
}
void write_all(int fd, const char *data, std::size_t size) {
    while (size) {
        const auto written = write(fd, data, size);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) throw std::runtime_error("cannot write input session log");
        data += written; size -= written;
    }
}
// Retain the tail when migrating a legacy unbounded log. Never load the whole
// old file into memory, and never follow a final symlink.
void bound_existing(const fs::path &path) {
    std::error_code error;
    if (!fs::exists(path, error) && !fs::is_symlink(path, error)) return;
    const int fd = open_log(path);
    struct stat status{};
    if (fstat(fd, &status) != 0) { close(fd); throw std::runtime_error("cannot inspect input log"); }
    try {
        if (status.st_size > static_cast<off_t>(SessionLog::limit)) {
            std::vector<char> tail(SessionLog::limit);
            std::size_t done = 0;
            while (done < tail.size()) {
                const auto count = pread(fd, tail.data() + done, tail.size() - done,
                    status.st_size - static_cast<off_t>(tail.size()) + static_cast<off_t>(done));
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) throw std::runtime_error("cannot retain input log tail");
                done += count;
            }
            if (ftruncate(fd, 0) != 0) throw std::runtime_error("cannot bound old input log");
            write_all(fd, tail.data(), tail.size());
        }
    } catch (...) { close(fd); throw; }
    close(fd);
}
}
SessionLog::SessionLog(const fs::path &path) : path_(path) {
    if (path_.has_parent_path()) fs::create_directories(path_.parent_path());
    for (const auto &file : {path_, fs::path(path_.string() + ".1"), fs::path(path_.string() + ".2")}) bound_existing(file);
    open();
}
SessionLog::~SessionLog() { if (fd_ >= 0) close(fd_); }
void SessionLog::open() {
    fd_ = open_log(path_);
    struct stat status{};
    if (fstat(fd_, &status) != 0) { close(fd_); fd_ = -1; throw std::runtime_error("cannot inspect input log"); }
    size_ = static_cast<std::size_t>(status.st_size);
}
void SessionLog::rotate() {
    const fs::path first = path_.string() + ".1", second = path_.string() + ".2";
    bool moved = false;
    try {
        if (fs::exists(first)) fs::rename(first, second);
        if (fs::exists(path_)) { fs::rename(path_, first); moved = true; }
        const int next = open_log(path_);
        struct stat status{};
        if (fstat(next, &status) != 0 || status.st_size != 0) {
            close(next);
            throw std::runtime_error("replacement input log is not empty");
        }
        // Keep the working descriptor until its replacement is usable.
        close(fd_); fd_ = next; size_ = 0;
    } catch (...) {
        std::error_code error;
        if (moved && !fs::exists(path_, error)) fs::rename(first, path_, error);
        // A failed history rename must not poison ostream or grow the log
        // without bound. Degrade to the still-open current inode; a later full
        // log will try normal rotation again. Real write errors still surface.
        if (ftruncate(fd_, 0) != 0) throw;
        size_ = 0;
        constexpr char warning[] = "Input log rotation failed; restarting the current log in place\n";
        write_all(fd_, warning, sizeof(warning) - 1);
        size_ = sizeof(warning) - 1;
    }
}
std::streamsize SessionLog::xsputn(const char *data, std::streamsize size) {
    std::streamsize done = 0;
    try {
        while (done < size) {
            if (size_ == limit) rotate();
            const auto count = std::min(static_cast<std::size_t>(size - done), limit - size_);
            write_all(fd_, data + done, count);
            size_ += count; done += static_cast<std::streamsize>(count);
        }
    } catch (...) { return done; }
    return done;
}
SessionLog::int_type SessionLog::overflow(int_type value) {
    if (traits_type::eq_int_type(value, traits_type::eof())) return traits_type::not_eof(value);
    const auto byte = traits_type::to_char_type(value);
    return xsputn(&byte, 1) == 1 ? value : traits_type::eof();
}

void notify_input_failure() {
    struct Delivery {
        GMainLoop *loop = g_main_loop_new(nullptr, FALSE);
        GCancellable *cancel = g_cancellable_new();
        guint timeout = 0;
    } delivery;
    delivery.timeout = g_timeout_add(1000, +[](void *data) -> gboolean {
        auto &value = *static_cast<Delivery *>(data);
        value.timeout = 0;
        g_cancellable_cancel(value.cancel);
        return G_SOURCE_REMOVE;
    }, &delivery);
    g_bus_get(G_BUS_TYPE_SESSION, delivery.cancel, +[](GObject *, GAsyncResult *result, void *data) {
        auto &value = *static_cast<Delivery *>(data);
        g_autoptr(GDBusConnection) bus = g_bus_get_finish(result, nullptr);
        if (!bus || g_cancellable_is_cancelled(value.cancel)) { g_main_loop_quit(value.loop); return; }
        g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
            "org.freedesktop.Notifications", "Notify",
            g_variant_new("(susss@as@a{sv}i)", "Spinel 输入法", 0u, "input-keyboard", "输入法已停止",
                "输入法未能启动或异常退出。可在系统设置的「外观与输入法」中点击「重新启动输入法」。",
                g_variant_new_strv(nullptr, 0), g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0), 10000),
            G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 750, value.cancel,
            +[](GObject *connection, GAsyncResult *completion, void *data) {
                g_autoptr(GVariant) response = g_dbus_connection_call_finish(G_DBUS_CONNECTION(connection), completion, nullptr);
                g_main_loop_quit(static_cast<Delivery *>(data)->loop);
            }, data);
    }, &delivery);
    g_main_loop_run(delivery.loop);
    if (delivery.timeout) g_source_remove(delivery.timeout);
    g_object_unref(delivery.cancel);
    g_main_loop_unref(delivery.loop);
}
}  // namespace spinel::ime
