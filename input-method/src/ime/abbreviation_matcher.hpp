#pragma once

#include "dictionary.hpp"
#include "pinyin_spelling.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_set>
#include <set>

namespace spinel::ime::detail {
// Collect while the loader already validates words. Only a small phonetic
// inventory is retained; adversarial non-pinyin data falls back to the bounded
// matcher instead of growing an unbounded auxiliary index.
struct SyllableInventory {
    std::set<std::string_view> values;
    bool overflow = false;
    void add(WordView word) {
        if (overflow) return;
        std::size_t begin = 0;
        for (const auto end : word.boundaries) {
            if (end - begin <= 6) values.insert(word.letters.substr(begin, end - begin));
            begin = end;
            if (values.size() > 1024) { values.clear(); overflow = true; return; }
        }
    }
    std::vector<std::string> finish() const {
        std::vector<std::string> result;
        for (const auto value : values) result.emplace_back(value);
        return result;
    }
};
inline bool token_boundary(const PinyinInput &input, std::size_t begin, std::size_t end) {
    const auto next = std::upper_bound(input.boundaries.begin(), input.boundaries.end(), begin);
    return next == input.boundaries.end() || *next >= end;
}

// Verify against the word's actual syllables. Traversal alone only narrows the
// initial index; it must never turn arbitrary syllable prefixes into aliases.
inline bool abbreviated_word(WordView word, const PinyinInput &input, std::size_t begin, std::size_t end) {
    if (word.boundaries.size() < 2) return false;
    // Bit 1: all full syllables; bit 2: at least one abbreviated syllable.
    std::array<unsigned char, max_input_bytes + 1> positions{};
    positions[begin] = 1;
    std::size_t syllable_begin = 0;
    for (const auto boundary : word.boundaries) {
        const auto syllable = word.letters.substr(syllable_begin, boundary - syllable_begin);
        syllable_begin = boundary;
        std::array<unsigned char, max_input_bytes + 1> next{};
        for (std::size_t pos = begin; pos < end; ++pos) {
            if (!positions[pos]) continue;
            const auto offer = [&](std::size_t length) {
                if (length > end - pos || !token_boundary(input, pos, pos + length) ||
                    !same_syllable(std::string_view(input.letters).substr(pos, length), syllable.substr(0, length))) return;
                next[pos + length] |= length == syllable.size() ? positions[pos] : 2;
            };
            offer(syllable.size());
            offer(1);
            if (syllable.starts_with("zh") || syllable.starts_with("ch") || syllable.starts_with("sh")) offer(2);
        }
        positions = next;
    }
    return (positions[end] & 2) != 0;
}

// The same bounded traversal works on the ordinary trie and compressed mmap
// edges. No generated spelling combinations or full dictionary scan are needed.
template<class Edges, class Words, class WordAt>
void append_abbreviations(const PinyinInput &input, std::size_t begin, std::size_t root,
                          std::vector<DictionaryMatch> &result, std::span<const std::string> syllables,
                          Edges edges, Words words, WordAt word_at) {
    constexpr std::size_t state_budget = 4096, word_budget = 8192, match_budget = 2048;
    struct State { std::size_t node, position; };
    std::vector<State> states{{root, begin}};
    std::unordered_set<std::uint64_t> visited;
    const auto key = [](std::size_t node, std::size_t pos) { return static_cast<std::uint64_t>(node) * (max_input_bytes + 1) + pos; };
    visited.insert(key(root, begin));
    std::size_t checked = 0, matches = 0;
    std::array<unsigned char, max_input_bytes + 1> tokens{};
    const auto allowed = [&](std::size_t pos) {
        if (tokens[pos]) return tokens[pos];
        unsigned char mask = 2; // One-letter initial.
        for (std::size_t take = 2; take <= 6 && pos + take <= input.letters.size(); ++take) {
            if (!token_boundary(input, pos, pos + take)) break;
            const auto token = std::string_view(input.letters).substr(pos, take);
            const auto found = std::lower_bound(syllables.begin(), syllables.end(), token,
                [](const std::string &value, std::string_view key) { return value < key; });
            bool alias = false;
            if (umlaut_syllable(token)) {
                std::string alternate(token); alternate[1] = alternate[1] == 'u' ? 'v' : 'u';
                alias = std::binary_search(syllables.begin(), syllables.end(), alternate);
            }
            if (syllables.empty() || (take == 2 && (token == "zh" || token == "ch" || token == "sh")) ||
                alias || (found != syllables.end() && *found == token)) mask |= 1u << take;
        }
        return tokens[pos] = mask;
    };
    for (std::size_t i = 0; i < states.size() && checked < word_budget && matches < match_budget; ++i) {
        const auto current = states[i];
        std::size_t accepted = 0;
        words(current.node, [&](std::size_t index) {
            if (checked == word_budget || matches == match_budget) return false;
            ++checked;
            if (abbreviated_word(word_at(index), input, begin, current.position)) {
                result.push_back({index, current.position, false, true});
                ++accepted; ++matches;
            }
            return accepted < 128;
        });
        if (current.position == input.letters.size()) continue;
        edges(current.node, [&](std::string_view label, std::size_t target) {
            std::array<bool, max_input_bytes + 1> positions{};
            positions[current.position] = true;
            for (const auto initial : label) {
                std::array<bool, max_input_bytes + 1> next{};
                for (std::size_t pos = current.position; pos < input.letters.size(); ++pos) {
                    if (!positions[pos] || input.letters[pos] != initial) continue;
                    // Standard pinyin syllables have at most six ASCII letters.
                    for (std::size_t take = 1; take <= 6 && pos + take <= input.letters.size(); ++take) {
                        if (allowed(pos) & (1u << take)) next[pos + take] = true;
                    }
                }
                positions = next;
            }
            for (std::size_t pos = current.position + 1; pos <= input.letters.size(); ++pos) {
                if (states.size() == state_budget) return;
                if (positions[pos] && visited.insert(key(target, pos)).second) states.push_back({target, pos});
            }
        });
    }
}
}  // namespace spinel::ime::detail
