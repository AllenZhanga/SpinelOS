#pragma once

#include "dictionary.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace spinel::ime {

struct Candidate {
    std::string text;
    double score = 0;
    bool completion = false;
};

class Decoder {
public:
    explicit Decoder(const Dictionary &dictionary) : dictionary_(dictionary) {}
    std::vector<Candidate> decode(std::string_view input, std::size_t limit = 9) const;

private:
    const Dictionary &dictionary_;
};

}  // namespace spinel::ime
