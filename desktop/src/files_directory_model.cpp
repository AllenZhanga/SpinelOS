#include "files_directory_model.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>

namespace spinel::files {
namespace fs = std::filesystem;
namespace {
std::string to_lower_copy(std::string name) {
    for (char &ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return name;
}
}
// Fast POSIX directory scan (1 fstatat syscall per entry, zero chrono clock conversions)
std::vector<DirItem> scan_dir_posix(const fs::path &dir, std::string *error, std::function<bool()> cancelled) {
    if (error) error->clear();
    std::vector<DirItem> out;
    struct Close { void operator()(DIR *directory) const { closedir(directory); } };
    std::unique_ptr<DIR, Close> directory(opendir(dir.c_str()));
    DIR *dp = directory.get();
    if (!dp) {
        if (error) *error = std::strerror(errno);
        return out;
    }
    int dfd = dirfd(dp);
    struct dirent *de = nullptr;
    for (;;) {
        if (cancelled && cancelled()) return {};
        errno = 0;
        de = readdir(dp);
        if (!de) { if (errno && error) *error = std::strerror(errno); break; }
        const char *name = de->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        DirItem it;
        it.name = name;
        it.path = dir / name;

        struct stat lst{};
        if (fstatat(dfd, name, &lst, AT_SYMLINK_NOFOLLOW) == 0) {
            it.is_symlink = S_ISLNK(lst.st_mode);
            struct stat st = lst;
            if (it.is_symlink) {
                struct stat target_st{};
                if (fstatat(dfd, name, &target_st, 0) == 0) st = target_st;
            }
            it.is_dir = S_ISDIR(st.st_mode);
            if (!it.is_dir && S_ISREG(st.st_mode)) {
                it.size = static_cast<std::uintmax_t>(st.st_size);
                it.is_exec = (st.st_mode & S_IXUSR) != 0;
            }
            it.mtime = st.st_mtime;
        } else {
            it.is_dir = (de->d_type == DT_DIR);
        }
        out.push_back(std::move(it));
    }

    if (cancelled && cancelled()) return {};
    std::sort(out.begin(), out.end(), [](const DirItem &a, const DirItem &b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
        return to_lower_copy(a.name) < to_lower_copy(b.name);
    });
    if (cancelled && cancelled()) return {};
    return out;
}

}
