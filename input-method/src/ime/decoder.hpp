#pragma once

#include "dictionary.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace spinel::ime {

class UserDictionary;
class EnglishLexicon;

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
    explicit Decoder(const Dictionary &dictionary, const UserDictionary *user = nullptr, const EnglishLexicon *english = nullptr)
        : dictionary_(dictionary), user_(user), english_(english) {}
    void set_user_dictionary(const UserDictionary *user) { user_ = user; }
    std::vector<Candidate> decode(std::string_view input, std::size_t limit = 9) const;
    std::vector<Candidate> candidates(std::string_view input, std::size_t limit = max_candidates) const;

private:
    void blend_english(std::string_view input, std::vector<Candidate> &candidates, std::size_t limit) const;
    const Dictionary &dictionary_;
    const UserDictionary *user_ = nullptr;
    const EnglishLexicon *english_ = nullptr;
};

}  // namespace spinel::ime
