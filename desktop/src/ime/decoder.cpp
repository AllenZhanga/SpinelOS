#include "decoder.hpp"

#include <algorithm>
#include <cmath>

namespace spinel::ime {
namespace {

constexpr std::size_t beam_width = 64;
constexpr std::size_t max_output_bytes = 4096;

bool better_candidate(const Candidate &lhs, const Candidate &rhs) {
    if (lhs.completion != rhs.completion) return !lhs.completion;
    if (lhs.score != rhs.score) return lhs.score > rhs.score;
    return lhs.text < rhs.text;
}

void offer_candidate(std::vector<Candidate> &paths, Candidate candidate) {
    auto duplicate = std::find_if(paths.begin(), paths.end(), [&](const Candidate &path) {
        return path.text == candidate.text;
    });
    if (duplicate != paths.end()) {
        if (!better_candidate(candidate, *duplicate)) return;
        paths.erase(duplicate);
    }
    const auto position = std::lower_bound(paths.begin(), paths.end(), candidate, better_candidate);
    paths.insert(position, std::move(candidate));
    if (paths.size() > beam_width) paths.pop_back();
}

}  // namespace

std::vector<Candidate> Decoder::decode(std::string_view raw, std::size_t limit) const {
    const auto input = parse_pinyin_input(raw);
    if (!input || dictionary_.size() == 0 || limit == 0) return {};
    limit = std::min(limit, max_candidates);
    const double log_mass = std::log(static_cast<double>(dictionary_.total_frequency()) +
                                     static_cast<double>(dictionary_.size()));
    std::vector<std::vector<Candidate>> paths(input->letters.size() + 1);
    paths[0].push_back({});
    for (std::size_t start = 0; start < input->letters.size(); ++start) {
        if (paths[start].empty()) continue;
        const auto matches = dictionary_.matches(*input, start);
        for (const auto &match : matches) {
            const auto &word = dictionary_.word(match.word_index);
            double score = std::log(static_cast<double>(word.frequency) + 1.0) - log_mass;
            if (match.completion) {
                const auto missing_letters = word.letters.size() - (match.end - start);
                score -= 2.0 + static_cast<double>(missing_letters) * 0.25;
            }
            for (const auto &prefix : paths[start]) {
                if (prefix.text.size() + word.text.size() > max_output_bytes) continue;
                offer_candidate(paths[match.end],
                                {prefix.text + word.text, prefix.score + score, match.completion});
            }
        }
    }
    auto result = std::move(paths.back());
    if (result.size() > limit) result.resize(limit);
    return result;
}

}  // namespace spinel::ime
