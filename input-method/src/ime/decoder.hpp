#pragma once

#include "dictionary.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace spinel::ime {

class UserDictionary;
class EnglishLexicon;
class BigramModel;

struct Candidate {
    std::string text;
    double score = 0;
    bool completion = false;
    std::size_t consumed = 0;
    bool abbreviated = false; // Default ranking tier; explicit personal choices override it.
    bool english = false;
};

class Decoder {
public:
    explicit Decoder(const Dictionary &dictionary, const UserDictionary *user = nullptr, const EnglishLexicon *english = nullptr,
                     bool fuzzy_pinyin = false, const BigramModel *bigrams = nullptr)
        : dictionary_(dictionary), user_(user), english_(english), fuzzy_pinyin_(fuzzy_pinyin), bigrams_(bigrams) {}
    void set_user_dictionary(const UserDictionary *user) { user_ = user; }
    void set_bigram_model(const BigramModel *bigrams) { bigrams_ = bigrams; }
    void set_fuzzy_pinyin(bool enabled) { fuzzy_pinyin_ = enabled; }
    bool fuzzy_pinyin() const { return fuzzy_pinyin_; }
    std::vector<Candidate> decode(std::string_view input, std::size_t limit = 9, std::string_view context = {}) const;
    std::vector<Candidate> candidates(std::string_view input, std::size_t limit = max_candidates, std::string_view context = {}) const;

private:
    std::vector<Candidate> decode_internal(std::string_view raw, std::size_t limit, bool promote_single_completion,
                                           std::string_view context = {}) const;
    void blend_english(std::string_view input, std::vector<Candidate> &candidates, std::size_t limit) const;
    const Dictionary &dictionary_;
    const UserDictionary *user_ = nullptr;
    const EnglishLexicon *english_ = nullptr;
    bool fuzzy_pinyin_ = false;
    const BigramModel *bigrams_ = nullptr;
};

}  // namespace spinel::ime
