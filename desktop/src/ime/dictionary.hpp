#pragma once

#include <cstddef>
#include <cstdint>
#include <istream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spinel::ime {

inline constexpr std::size_t max_input_bytes = 128;
inline constexpr std::size_t max_candidates = 32;

struct PinyinInput {
    std::string letters;
    std::vector<std::size_t> boundaries;
};

std::optional<PinyinInput> parse_pinyin_input(std::string_view input);

struct Word {
    std::string text;
    std::string pronunciation;
    std::string letters;
    std::vector<std::size_t> boundaries;
    std::uint32_t frequency = 1;
};

struct DictionaryMatch {
    std::size_t word_index;
    std::size_t end;
    bool completion;
};

struct DictionaryLoadResult {
    bool ok = false;
    std::size_t entries = 0;
    std::size_t duplicates = 0;
    std::size_t error_line = 0;
    std::string error;
};

class Dictionary {
public:
    DictionaryLoadResult load(std::istream &input);
    std::size_t size() const { return words_.size(); }
    std::uint64_t total_frequency() const { return total_frequency_; }
    const Word &word(std::size_t index) const { return words_.at(index); }
    std::vector<DictionaryMatch> matches(const PinyinInput &input, std::size_t start) const;

private:
    struct Node {
        std::vector<std::pair<char, std::size_t>> children;
        std::vector<std::size_t> words;
        std::vector<std::size_t> completions;
    };

    void build_index();
    std::optional<std::size_t> child(std::size_t node, char letter) const;
    bool matches_boundaries(const Word &word, const PinyinInput &input,
                            std::size_t start, std::size_t end) const;

    std::vector<Word> words_;
    std::vector<Node> nodes_;
    std::uint64_t total_frequency_ = 0;
};

}  // namespace spinel::ime
