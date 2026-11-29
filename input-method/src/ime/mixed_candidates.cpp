#include "decoder.hpp"
#include "english_lexicon.hpp"
#include "user_dictionary.hpp"
#include <algorithm>
#include <cmath>

namespace spinel::ime {
void Decoder::blend_english(std::string_view raw, std::vector<Candidate> &result, std::size_t limit) const {
    const auto key = english_key(raw);
    if (key.empty()) return; // Apostrophes explicitly disambiguate pinyin.
    const bool capitals = std::any_of(raw.begin(), raw.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
    const bool chinese_full = std::any_of(result.begin(), result.end(), [&](const auto &candidate) {
        return !candidate.completion && !candidate.abbreviated && candidate.consumed == raw.size();
    });
    struct Choice { Candidate candidate; std::uint32_t count; };
    std::vector<Choice> choices;
    const auto canonical = english_->lookup(raw, false);
    for (auto &word : english_->lookup(raw, !chinese_full || capitals))
        choices.push_back({{std::move(word.text), std::log1p(word.priority), word.completion, raw.size(), false, true}, 0});
    std::uint32_t chinese_count = 0;
    if (user_) for (const auto &word : user_->lookup(raw)) {
        const auto word_key = english_key(word.text);
        if (word_key.empty()) { chinese_count = std::max(chinese_count, word.count); continue; }
        const bool completion = word_key.size() > key.size() && word_key.starts_with(key);
        const auto text = !canonical.empty() && word_key == key
            ? canonical.front().text : english_spelling(raw, word.text);
        auto found = std::find_if(choices.begin(), choices.end(), [&](const auto &choice) { return choice.candidate.text == text; });
        if (found == choices.end()) choices.push_back({{text, 0, completion, raw.size(), false, true}, word.count});
        else { found->count = word.count; found->candidate.completion = completion; }
    }
    if (choices.empty() && capitals) choices.push_back({{std::string(raw), 0, false, raw.size(), false, true}, 0});
    if (choices.empty()) return;
    std::sort(choices.begin(), choices.end(), [](const auto &a, const auto &b) {
        if (a.count != b.count) return a.count > b.count;
        if (a.candidate.completion != b.candidate.completion) return !a.candidate.completion;
        if (a.candidate.score != b.candidate.score) return a.candidate.score > b.candidate.score;
        return a.candidate.text < b.candidate.text;
    });
    if (choices.size() > 3) choices.resize(3);
    const bool short_chinese = raw.size() <= 2 && std::any_of(result.begin(), result.end(), [&](const auto &candidate) {
        return !candidate.completion && candidate.consumed == raw.size();
    });
    const bool preferred = capitals || (!chinese_full && !short_chinese) ||
                           (choices.front().count >= 2 && choices.front().count > chinese_count);
    std::size_t position = preferred ? 0 : std::min(std::size_t{1}, result.size());
    for (auto &choice : choices) {
        const auto duplicate = std::find_if(result.begin(), result.end(), [&](const auto &candidate) { return candidate.text == choice.candidate.text; });
        if (duplicate != result.end()) result.erase(duplicate);
        position = std::min(position, result.size());
        result.insert(result.begin() + position++, std::move(choice.candidate));
    }
    if (result.size() > limit) result.resize(limit);
}
}
