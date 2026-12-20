#pragma once

#include "decoder.hpp"
#include "voice.hpp"
#include <cstdint>
#include <filesystem>

namespace spinel::ime {

class BigramModel;

struct WaylandOptions {
    const EnglishLexicon *english_lexicon = nullptr;
    BigramModel *bigrams = nullptr;
    std::filesystem::path system_dictionary_path;
    int ready_fd = -1;
    std::filesystem::path preferences_path;
    bool control_bus = true;
    bool xim = false;
    bool recover_preedit = false;
    std::size_t page_size = 7;
    bool chinese = true;
    bool shift_switch = true;
    bool learning = true;
    bool light = true;
    bool fuzzy_pinyin = false;
    VoicePreferences voice;
    unsigned exit_after_ms = 0;
};

int run_wayland(Dictionary &dictionary, UserDictionary *personal, const WaylandOptions &options);

}  // namespace spinel::ime
