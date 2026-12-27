#pragma once

#include "preferences.hpp"
#include <cstdint>
#include <string>
#include <optional>

namespace spinel::ime {

inline constexpr char control_name[] = "org.spinelos.InputMethod1";
inline constexpr char control_path[] = "/org/spinelos/InputMethod1";
inline constexpr char control_interface[] = "org.spinelos.InputMethod1";

struct ControlState {
    bool present = false, running = false, chinese = true, active = false, learning = true, xim = false;
    Preferences preferences;
    std::uint64_t dictionary_entries = 0;
    std::uint64_t personal_entries = 0;
    bool voice_ready = false;
};

// No auto-start: a status query must never switch the desktop's input backend.
ControlState query_native_input();
bool set_native_input_mode(bool chinese, std::string &error);
bool stop_native_input(std::string &error);
struct PreferencePatch {
    std::optional<std::size_t> page_size;
    std::optional<bool> shift_switch, light, fuzzy_pinyin;
    std::optional<bool> voice_enabled;
    std::optional<bool> voice_polish;
    std::optional<std::string> voice_key, voice_provider, voice_endpoint, voice_model;
};
bool set_native_input_preferences(const PreferencePatch &preferences, std::string &error);
// Empty key clears the stored credential. Never returns the credential to clients.
bool set_native_voice_key(const std::string &key, std::string &error);
// Empty path reloads the active merged user dictionary or base system dictionary.
bool reload_native_dictionary(const std::string &path, std::string &error);
bool clear_native_personal_learning(std::string &error);

}  // namespace spinel::ime
