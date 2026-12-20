#pragma once

#include "app_state.hpp"

#include <cstdint>
#include <string>
#include <vector>

struct ImeDictPackInfo {
    std::string id;
    std::string name;
    std::string format;  // "scel" | "yaml" | "tsv"
    bool enabled = true;
    std::uint64_t entries = 0;
    std::string added_at;
};

struct ImeCustomPhrase {
    std::string word;
    std::string pinyin;
    std::uint32_t frequency = 50000;
};

struct ImeDictState {
    std::uint64_t dictionary_entries = 0;
    std::uint64_t personal_entries = 0;
    bool using_merged = false;
    std::vector<ImeDictPackInfo> packs;
    std::vector<ImeCustomPhrase> custom_phrases;
};

ImeDictState load_ime_dict_state();
bool rebuild_user_ime_dictionary(std::string &error);
bool import_ime_dict_pack(const std::string &src_path,
                          std::string &summary_out,
                          std::string &error);
bool toggle_ime_dict_pack(const std::string &id, bool enabled, std::string &error);
bool remove_ime_dict_pack(const std::string &id, std::string &error);
bool upsert_ime_custom_phrase(const std::string &word,
                              const std::string &pinyin,
                              std::uint32_t frequency,
                              std::string &error);
bool remove_ime_custom_phrase(const std::string &word,
                              const std::string &pinyin,
                              std::string &error);
bool clear_ime_personal_learning(std::string &error);
void push_ime_dict_state(AppState *state);
