#include "voice.hpp"
#include "storage.hpp"
#include <gio/gio.h>
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace spinel::ime {
namespace {
std::filesystem::path secret_path(const std::filesystem::path &config) {
    return config.parent_path() / (config.filename().string() + ".voice-secret");
}
bool safe_key(const std::string &key) {
    return key.size() <= 512 && std::all_of(key.begin(), key.end(), [](unsigned char c) { return c >= 33 && c <= 126; });
}
}
bool valid_voice_preferences(const VoicePreferences &value) {
    const bool key_ok = value.key == "Control_R" || value.key == "Control_L" ||
        value.key == "F8" || value.key == "F9" || value.key == "F10" || value.key == "F12";
    if (!key_ok || (value.provider != "deepseek" && value.provider != "openai") || value.model.empty() ||
        value.model.size() > 128 || !safe_key(value.model) || value.endpoint.size() > 1024) return false;
    g_autoptr(GUri) uri = g_uri_parse(value.endpoint.c_str(), G_URI_FLAGS_NONE, nullptr);
    return uri && g_strcmp0(g_uri_get_scheme(uri), "https") == 0 && g_uri_get_host(uri) &&
        *g_uri_get_host(uri) && !g_uri_get_userinfo(uri) && !g_uri_get_fragment(uri) && !g_uri_get_query(uri) &&
        std::none_of(value.endpoint.begin(), value.endpoint.end(), [](unsigned char c) { return c <= 32 || c >= 127; });
}
bool voice_key_ready(const std::filesystem::path &config, const VoicePreferences &value) {
    const auto path = secret_path(config);
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st{};
    char buffer[2049]{};
    const bool safe = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_nlink == 1 &&
        !(st.st_mode & 0077) && st.st_size > 0 && st.st_size <= 2048;
    const auto size = safe ? read(fd, buffer, sizeof(buffer)) : -1;
    close(fd);
    if (size <= 0 || size > 2048) return false;
    const std::string text(buffer, size);
    std::fill(std::begin(buffer), std::end(buffer), '\0');
    const auto prefix = "endpoint=" + value.endpoint + "\napi_key=";
    if (!text.starts_with(prefix) || !text.ends_with('\n')) return false;
    const auto key = text.substr(prefix.size(), text.size() - prefix.size() - 1);
    return !key.empty() && safe_key(key);
}
bool save_voice_key(const std::filesystem::path &config, const VoicePreferences &value,
                    const std::string &key, std::string &error) {
    if (!valid_voice_preferences(value) || !safe_key(key)) { error = "API Key 或语音服务地址无效"; return false; }
    const auto path = secret_path(config);
    const auto text = "endpoint=" + value.endpoint + "\napi_key=" + key + "\n";
    return storage::atomic_write(path, {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()}, error);
}
} // namespace spinel::ime
