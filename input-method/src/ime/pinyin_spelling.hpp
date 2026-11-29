#pragma once

#include "dictionary.hpp"
#include <algorithm>

namespace spinel::ime::detail {

inline bool umlaut_syllable(std::string_view value) {
    return value.size() == 3 && (value[0] == 'l' || value[0] == 'n') &&
        (value[1] == 'u' || value[1] == 'v') && value[2] == 'e';
}
inline bool same_syllable(std::string_view left, std::string_view right) {
    return left == right || (umlaut_syllable(left) && umlaut_syllable(right) && left[0] == right[0]);
}
inline bool alias_letter(const PinyinInput &input, std::size_t pos, char letter) {
    if (!pos || pos + 1 >= input.letters.size() || input.letters[pos] == letter ||
        (letter != 'u' && letter != 'v') || !umlaut_syllable(std::string_view(input.letters).substr(pos - 1, 3))) return false;
    return !std::binary_search(input.boundaries.begin(), input.boundaries.end(), pos) &&
        !std::binary_search(input.boundaries.begin(), input.boundaries.end(), pos + 1);
}
inline bool has_spelling_alias(const PinyinInput &input, std::size_t start) {
    for (auto pos = start + 1; pos + 1 < input.letters.size(); ++pos)
        if (alias_letter(input, pos, input.letters[pos] == 'u' ? 'v' : 'u')) return true;
    return false;
}
// An alternate trie edge is valid only inside an entire lue/lve or nue/nve
// syllable, never by joining the separate syllables lv + e or lu + e.
inline bool valid_spelling_alias(WordView word, const PinyinInput &input, std::size_t start, std::size_t end) {
    if (end - start > word.letters.size()) return false;
    for (std::size_t pos = 0; pos < end - start; ++pos) {
        if (word.letters[pos] == input.letters[start + pos]) continue;
        const auto boundary = std::upper_bound(word.boundaries.begin(), word.boundaries.end(), pos);
        if (boundary == word.boundaries.end()) return false;
        const std::size_t syllable = boundary == word.boundaries.begin() ? 0 : *(boundary - 1);
        if (pos != syllable + 1 || !umlaut_syllable(word.letters.substr(syllable, *boundary - syllable)) ||
            !alias_letter(input, start + pos, word.letters[pos])) return false;
    }
    return true;
}

// Traverse only real trie edges; repeated aliases cannot generate an
// exponential spelling list or scan the dictionary. Literal lookup remains on
// its existing path and is never truncated by this additional search budget.
template<class Edges, class Words, class Accept>
void append_spelling_aliases(const PinyinInput &input, std::size_t start,
                            std::vector<DictionaryMatch> &result, Edges edges, Words words, Accept accept) {
    if (!has_spelling_alias(input, start)) return;
    struct State { std::size_t node, pos; bool aliased; };
    constexpr std::size_t state_limit = 4096, word_limit = 8192, match_limit = 2048;
    std::vector<State> pending{{0, start, false}};
    std::size_t visited = 0, checked = 0, matches = 0;
    while (!pending.empty() && visited++ < state_limit && checked < word_limit && matches < match_limit) {
        const auto current = pending.back(); pending.pop_back();
        if (current.aliased) {
            for (const bool completion : {false, true}) {
                if (completion && current.pos != input.letters.size()) continue;
                std::size_t completed = 0;
                words(current.node, completion, [&](std::size_t index) {
                    if (checked == word_limit || matches == match_limit) return false;
                    ++checked;
                    if (accept(index, current.pos)) {
                        result.push_back({index, current.pos, completion}); ++matches;
                        if (completion && ++completed == 128) return false;
                    }
                    return true;
                });
            }
        }
        edges(current.node, [&](std::string_view label, std::size_t target) {
            if (label.size() > input.letters.size() - current.pos || pending.size() == state_limit) return;
            bool aliased = current.aliased;
            for (std::size_t offset = 0; offset < label.size(); ++offset) {
                const auto pos = current.pos + offset;
                if (input.letters[pos] == label[offset]) continue;
                if (!alias_letter(input, pos, label[offset])) return;
                aliased = true;
            }
            pending.push_back({target, current.pos + label.size(), aliased});
        });
    }
}

}  // namespace spinel::ime::detail
