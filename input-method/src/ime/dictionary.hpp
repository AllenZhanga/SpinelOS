#pragma once

#include <cstddef>
#include <cstdint>
#include <istream>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace spinel::ime {

inline constexpr std::size_t max_input_bytes = 128;
inline constexpr std::size_t max_candidates = 32;
inline constexpr std::size_t max_text_bytes = 4000;

struct PinyinInput {
    std::string letters;
    std::vector<std::size_t> boundaries;
};

std::optional<PinyinInput> parse_pinyin_input(std::string_view input);
bool valid_dictionary_text(std::string_view text);
bool valid_pinyin_syllable(std::string_view syllable);

struct Word {
    std::string text;
    std::string pronunciation;
    std::string letters;
    std::vector<std::uint8_t> boundaries;
    std::uint32_t frequency = 1;
};

struct WordView {
    std::string_view text, pronunciation, letters;
    std::span<const std::uint8_t> boundaries;
    std::uint32_t frequency;
};

struct MappedDictionary;

struct DictionaryMatch {
    std::size_t word_index;
    std::size_t end;
    bool completion;
    bool abbreviated = false;
};

struct DictionaryLoadResult {
    bool ok = false;
    std::size_t entries = 0;
    std::size_t duplicates = 0;
    std::size_t error_line = 0;
    std::size_t error_source = 0;
    std::string error;
};

class Dictionary {
public:
    DictionaryLoadResult load(std::istream &input);
    DictionaryLoadResult load(std::span<std::istream *const> inputs);
    DictionaryLoadResult load_with_base(const std::filesystem::path &base_binary,
                                        std::span<std::istream *const> extra_inputs);
    DictionaryLoadResult load_binary(const std::filesystem::path &path);
    bool save_binary(const std::filesystem::path &path, std::string &error) const;
    bool mapped() const { return static_cast<bool>(mapping_); }
    std::size_t size() const { return word_count_; }
    std::uint64_t total_frequency() const { return total_frequency_; }
    WordView word(std::size_t index) const;
    std::vector<DictionaryMatch> matches(const PinyinInput &input, std::size_t start) const;
    std::vector<std::size_t> exact_words(std::string_view letters, std::size_t limit = 8) const;
    std::vector<std::size_t> prefix_completions(const PinyinInput &input, std::size_t limit = 8) const;

private:
    struct Node {
        std::vector<std::pair<char, std::size_t>> children;
        std::vector<std::size_t> words;
        std::vector<std::size_t> completions;
    };

    void build_index();
    std::optional<std::size_t> child(std::size_t node, char letter) const;
    bool matches_boundaries(WordView word, const PinyinInput &input,
                            std::size_t start, std::size_t end) const;
    std::vector<DictionaryMatch> mapped_matches(const PinyinInput &input, std::size_t start) const;
    std::vector<std::size_t> mapped_exact_words(std::string_view letters, std::size_t limit) const;
    std::vector<std::size_t> mapped_prefix_completions(const PinyinInput &input, std::size_t limit) const;
    bool append_streams(std::span<std::istream *const> inputs,
                        std::unordered_map<std::string, std::size_t> &duplicates,
                        DictionaryLoadResult &result);
    void append_initial_matches(const PinyinInput &input, std::size_t start,
                                std::vector<DictionaryMatch> &result) const;

    std::vector<Word> words_;
    std::vector<Node> nodes_;
    std::vector<std::string> syllables_;
    std::uint64_t total_frequency_ = 0;
    std::size_t word_count_ = 0;
    std::shared_ptr<const MappedDictionary> mapping_;
};

}  // namespace spinel::ime
