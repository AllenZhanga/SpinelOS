#include "preferences.hpp"
#include "storage.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace spinel::ime {
namespace {
std::string trim(std::string text) {
    const auto first = text.find_first_not_of(" \t\r");
    return first == std::string::npos ? "" : text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}
}

bool parse_preferences(std::string_view text, Preferences &preferences, std::string &error) {
    if (text.size() > 4096) { error = "input preferences exceed 4096 bytes"; return false; }
    Preferences next;
    std::set<std::string> keys;
    std::istringstream stream{std::string(text)};
    std::string line;
    while (std::getline(stream, line)) {
        line = trim(line);
        if (line.empty() || line.starts_with('#')) continue;
        const auto equal = line.find('=');
        if (equal == std::string::npos) { error = "invalid input preference line"; return false; }
        const auto key = trim(line.substr(0, equal)), value = trim(line.substr(equal + 1));
        if (!keys.insert(key).second) { error = "duplicate input preference"; return false; }
        if (key == "version" && value == "1") continue;
        if (key == "voice_enabled" && (value == "true" || value == "false")) next.voice.enabled = value == "true";
        else if (key == "voice_polish" && (value == "true" || value == "false")) next.voice.polish = value == "true";
        else if (key == "voice_key") next.voice.key = value;
        else if (key == "voice_provider") next.voice.provider = value;
        else if (key == "voice_endpoint") next.voice.endpoint = value;
        else if (key == "voice_model") next.voice.model = value;
        else if (key == "page_size" && value.size() == 1 && value[0] >= '3' && value[0] <= '9') next.page_size = value[0] - '0';
        else if ((key == "shift_switch" || key == "light" || key == "fuzzy_pinyin") && (value == "true" || value == "false")) {
            const bool flag = value == "true";
            if (key == "light") next.light = flag;
            else if (key == "shift_switch") next.shift_switch = flag;
            else next.fuzzy_pinyin = flag;
        } else { error = "unknown or invalid input preference: " + key; return false; }
    }
    if (!valid_voice_preferences(next.voice)) { error = "invalid voice input preferences"; return false; }
    preferences = next;
    return true;
}

bool load_preferences(const std::filesystem::path &path, Preferences &preferences, std::string &error) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) { preferences = {}; return true; }
        error = std::strerror(errno); return false;
    }
    struct stat info{};
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_size < 0 || info.st_size > 4096) {
        close(fd); error = "input preferences must be an owned regular file of at most 4096 bytes"; return false;
    }
    std::string text;
    char buffer[1024];
    for (;;) {
        const auto count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { error = std::strerror(errno); close(fd); return false; }
        if (!count) break;
        text.append(buffer, count);
        if (text.size() > 4096) { close(fd); error = "input preferences grew beyond 4096 bytes"; return false; }
    }
    close(fd);
    return parse_preferences(text, preferences, error);
}

bool save_preferences(const std::filesystem::path &path, const Preferences &preferences, std::string &error) {
    if (preferences.page_size < 3 || preferences.page_size > 9) { error = "candidate page size must be between 3 and 9"; return false; }
    if (!valid_voice_preferences(preferences.voice)) { error = "invalid voice input preferences"; return false; }
    const auto text = "version=1\npage_size=" + std::to_string(preferences.page_size) +
        "\nshift_switch=" + (preferences.shift_switch ? "true" : "false") +
        "\nlight=" + (preferences.light ? "true" : "false") +
        "\nfuzzy_pinyin=" + (preferences.fuzzy_pinyin ? "true\n" : "false\n") +
        "voice_enabled=" + (preferences.voice.enabled ? "true\n" : "false\n") +
        "voice_polish=" + (preferences.voice.polish ? "true\n" : "false\n") +
        "voice_key=" + preferences.voice.key + "\nvoice_provider=" + preferences.voice.provider +
        "\nvoice_endpoint=" + preferences.voice.endpoint + "\nvoice_model=" + preferences.voice.model + "\n";
    return storage::atomic_write(path, {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()}, error);
}

}  // namespace spinel::ime
