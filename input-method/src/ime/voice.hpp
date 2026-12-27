#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace spinel::ime {
struct VoicePreferences {
    bool enabled = false;
    bool polish = true;
    std::string key = "Control_R";
    std::string provider = "deepseek";
    std::string endpoint = "https://api.deepseek.com/v1/tools/asr";
    std::string model = "gpt-transcribe";
    bool operator==(const VoicePreferences &) const = default;
};
bool valid_voice_preferences(const VoicePreferences &value);
bool voice_key_ready(const std::filesystem::path &config, const VoicePreferences &value);
bool save_voice_key(const std::filesystem::path &config, const VoicePreferences &value,
                    const std::string &key, std::string &error);

// One asynchronous helper owns capture and HTTPS. No audio or credentials in
// argv, logs, clipboard or temporary recordings. Callbacks run on GLib's loop.
class VoiceInput {
public:
    using Result = std::function<void(std::string text, std::string error)>;
    using Progress = std::function<void(std::string status, std::string preview)>;
    VoiceInput();
    ~VoiceInput();
    bool start(const std::filesystem::path &config, Result result, Progress progress = {});
    bool finish();
    void cancel();
    bool busy() const;
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
} // namespace spinel::ime
