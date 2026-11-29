#include "path_statistics.hpp"
#include <sys/stat.h>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <iostream>
namespace fs = std::filesystem;
using namespace spinel::files;
int failures = 0;
#define CHECK(v) do { if (!(v)) { std::cerr << "FAIL " << __LINE__ << ": " #v "\n"; ++failures; } } while (0)
int main() {
    g_autofree char *temporary = g_dir_make_tmp("spinel-properties-XXXXXX", nullptr);
    if (!temporary) return 2;
    fs::path root(temporary), folder = root / "资料";
    fs::create_directories(folder / "empty");
    std::ofstream(folder / "hello.txt") << "hello";
    fs::create_hard_link(folder / "hello.txt", folder / "second.txt");
    { std::ofstream sparse(folder / "sparse"); sparse.seekp(4 * 1024 * 1024); sparse.put('x'); }
    fs::create_directory_symlink(".", folder / "loop");
    fs::create_directory_symlink(root, folder / "outside");
    fs::create_symlink("missing", folder / "broken");
    struct stat info{};
    std::uintmax_t expected = 5 + 4 * 1024 * 1024 + 1;
    for (const char *name : {"loop", "outside", "broken"}) { lstat((folder / name).c_str(), &info); expected += info.st_size; }
    unsigned callbacks = 0;
    auto stats = path_statistics(folder, nullptr, [&](const PathStatistics &) { ++callbacks; });
    CHECK(stats.complete && !stats.cancelled && !stats.unreadable && callbacks >= 2);
    CHECK(stats.files == 3 && stats.directories == 1 && stats.links == 3 && stats.other == 0);
    CHECK(stats.bytes == expected && stats.allocated < stats.bytes);
    auto link = path_statistics(folder / "outside");
    CHECK(link.links == 1 && link.files == 0 && link.directories == 0 && link.complete);
    auto missing = path_statistics(folder / "missing");
    CHECK(missing.unreadable == 1 && !missing.error.empty());
    auto file = path_statistics(folder / "hello.txt");
    CHECK(file.files == 1 && file.bytes == 5 && file.complete);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    stats = path_statistics(folder, cancel, [&](const PathStatistics &) { g_cancellable_cancel(cancel); });
    CHECK(stats.cancelled && !stats.complete && stats.bytes == 0);
    if (geteuid() != 0) {
        fs::create_directories(folder / "private");
        std::ofstream(folder / "private/secret") << "unreadable data";
        fs::permissions(folder / "private", fs::perms::none);
        stats = path_statistics(folder);
        CHECK(stats.complete && stats.unreadable == 1 && stats.files == 3 && stats.bytes == expected);
        fs::permissions(folder / "private", fs::perms::owner_all);
    }
    fs::remove_all(root);
    if (!failures) std::cout << "PASS folder/file sizes, sparse allocation, hard links, symlink boundaries, cancellation and incomplete results\n";
    return failures ? 1 : 0;
}
