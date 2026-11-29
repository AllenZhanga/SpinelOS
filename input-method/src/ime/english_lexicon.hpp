#pragma once
#include "dictionary.hpp"

namespace spinel::ime {

std::string english_key(std::string_view text);
std::string english_spelling(std::string_view input, std::string_view canonical);

struct EnglishMatch { std::string text; std::uint32_t priority; bool completion; };

// Optional offline data source; independent of the binary pinyin dictionary.
class EnglishLexicon {
public:
    DictionaryLoadResult load(std::istream &input);
    DictionaryLoadResult load_file(const std::filesystem::path &path);
    std::vector<EnglishMatch> lookup(std::string_view input, bool complete, std::size_t limit = 3) const;
    std::size_t size() const { return words_.size(); }
private:
    struct Entry { std::string key, text; std::uint32_t priority; };
    std::vector<Entry> words_;
};
}
