#include "files_directory_model.hpp"
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace fs = std::filesystem;
int main() {
    char name[] = "/tmp/spinel-directory-model-XXXXXX";
    if (!mkdtemp(name)) return 2;
    const fs::path root(name);
    struct Cleanup { fs::path path; ~Cleanup() { fs::remove_all(path); } } cleanup{root};
    fs::create_directory(root / "Z-folder");
    std::ofstream(root / "A-file") << "data";
    std::ofstream(root / ".hidden") << "hidden";
    fs::permissions(root / "A-file", fs::perms::owner_exec, fs::perm_options::add);
    fs::create_symlink("A-file", root / "link");
    fs::create_symlink("missing", root / "broken");
    std::string error;
    auto rows = spinel::files::scan_dir_posix(root, &error);
    if (!error.empty() || rows.size() != 5 || rows[0].name != "Z-folder" || !rows[0].is_dir) return 1;
    bool executable = false, link = false, broken = false;
    for (const auto &item : rows) {
        if (item.name == "A-file") executable = item.is_exec && item.size == 4;
        if (item.name == "link") link = item.is_symlink && item.size == 4;
        if (item.name == "broken") broken = item.is_symlink && !item.is_dir;
    }
    if (!executable || !link || !broken) return 1;
    rows = spinel::files::scan_dir_posix(root / "missing", &error);
    if (!rows.empty() || error.empty()) return 1;
    unsigned visited = 0;
    rows = spinel::files::scan_dir_posix(root, &error, [&] { return ++visited > 3; });
    if (!rows.empty() || !error.empty() || visited <= 3) return 1;
    std::cout << "PASS directory ordering, metadata, hidden/exec/symlink, failure and cancellation\n";
}
