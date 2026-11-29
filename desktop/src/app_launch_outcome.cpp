#include "app_launch_outcome.hpp"
#include <glib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <charconv>
#include <algorithm>
#include <fstream>
#include <optional>
#include <sstream>

namespace {
namespace fs = std::filesystem;
bool default_feishu_command(const std::vector<std::string> &args, std::size_t index) {
    for (unsigned depth = 0; depth < 4 && index < args.size(); ++depth) {
        const auto name = fs::path(args[index]).filename();
        if (name == "distrobox-enter") {
            auto separator = std::find(args.begin() + index + 1, args.end(), "--");
            if (separator == args.end()) return false;
            for (auto option = args.begin() + index + 1; option != separator; ++option) {
                if ((*option == "-n" || *option == "--name") && std::next(option) != separator) ++option;
                else if (!option->starts_with("--name=")) return false;
            }
            index = separator - args.begin() + 1;
        } else if (name == "env") {
            ++index;
            while (index < args.size()) {
                if (args[index] == "-u" || args[index] == "--unset") {
                    if (index + 1 >= args.size() || args[index + 1] == "HOME" || args[index + 1] == "XDG_CONFIG_HOME") return false;
                    index += 2; continue;
                }
                if (args[index].starts_with("--unset=")) {
                    if (args[index] == "--unset=HOME" || args[index] == "--unset=XDG_CONFIG_HOME") return false;
                    ++index; continue;
                }
                if (args[index] == "--") { ++index; break; }
                // HOME/profile overrides need their own evidence, not the desktop profile.
                if (args[index].find('=') != std::string::npos && !args[index].starts_with('-')) {
                    if (!args[index].starts_with("GDK_BACKEND=") && !args[index].starts_with("GTK_IM_MODULE=")) return false;
                    ++index; continue;
                }
                break;
            }
        } else {
            if (name != "feishu" && name != "bytedance-feishu" && name != "bytedance-feishu-stable") return false;
            for (++index; index < args.size(); ++index)
                if (args[index] != "--ozone-platform=wayland" && args[index] != "--enable-wayland-ime" &&
                    args[index] != "--wayland-text-input-version=3") return false;
            return true;
        }
    }
    return false;
}
struct Instance {
    std::string lock, cookie, executable, start_time;
    bool operator==(const Instance &) const = default;
};
std::optional<Instance> read_instance(const fs::path &profile) {
    std::error_code ec;
    Instance result;
    result.lock = fs::read_symlink(profile / "SingletonLock", ec).string();
    if (ec) return {};
    result.cookie = fs::read_symlink(profile / "SingletonCookie", ec).string();
    if (ec || result.cookie.empty()) return {};
    const auto separator = result.lock.rfind('-');
    if (separator == std::string::npos) return {};
    char hostname[256]{};
    if (gethostname(hostname, sizeof(hostname) - 1) || result.lock.substr(0, separator) != hostname) return {};
    int pid = 0; const auto number = std::string_view(result.lock).substr(separator + 1);
    const auto parsed = std::from_chars(number.data(), number.data() + number.size(), pid);
    if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size() || pid <= 1) return {};
    const auto process = fs::path("/proc") / std::to_string(pid);
    struct stat info{};
    if (stat(process.c_str(), &info) || info.st_uid != getuid()) return {};
    result.executable = fs::read_symlink(process / "exe", ec).string();
    if (ec || fs::path(result.executable).filename() != "feishu") return {};
    std::ifstream input(process / "stat"); std::string line;
    if (!std::getline(input, line)) return {};
    const auto end = line.rfind(')');
    if (end == std::string::npos) return {};
    std::istringstream fields(line.substr(end + 1)); std::string field;
    for (unsigned i = 3; i <= 22; ++i) {
        if (!(fields >> field)) return {};
        if (i == 3 && (field == "Z" || field == "X")) return {};
    }
    result.start_time = field; // PID reuse cannot satisfy the same instance proof.
    return result;
}
}
SpawnExitCheck capture_app_handoff(const std::vector<std::string> &args, std::size_t program_index) {
    if (!default_feishu_command(args, program_index)) return {};
    const auto profile = std::filesystem::path(g_get_user_config_dir()) / "LarkShell";
    const auto before = read_instance(profile);
    if (!before) return {};
    // This Feishu build sends START, receives ACK and exits with 0x20000022.
    // POSIX wait exposes only the low byte (34). Never accept 34 globally,
    // on a cold launch, with a changed instance/profile, or for a crash signal.
    return [profile, before = *before](int code, int signal) {
        if (code != 34 || signal) return false;
        const auto after = read_instance(profile);
        return after && *after == before;
    };
}
