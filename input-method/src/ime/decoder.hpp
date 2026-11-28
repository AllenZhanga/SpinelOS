#pragma once

#include "dictionary.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace spinel::ime {

class UserDictionary;

struct Candidate {
    std::string text;
    double score = 0;
    bool completion = false;
    std::size_t consumed = 0;
    bool abbreviated = false; // Default ranking tier; explicit personal choices override it.
};

class Decoder {
public:
    explicit Decoder(const Dictionary &dictionary, const UserDictionary *user = nullptr) : dictionary_(dictionary), user_(user) {}
    void set_user_dictionary(const UserDictionary *user) { user_ = user; }
    std::vector<Candidate> decode(std::string_view input, std::size_t limit = 9) const;
    std::vector<Candidate> candidates(std::string_view input, std::size_t limit = max_candidates) const;

private:
    const Dictionary &dictionary_;
    const UserDictionary *user_ = nullptr;
};

}  // namespace spinel::ime
