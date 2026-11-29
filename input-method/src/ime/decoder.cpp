#include "decoder.hpp"
#include "user_dictionary.hpp"
#include "english_lexicon.hpp"

#include <algorithm>
#include <cmath>

namespace spinel::ime {
namespace {

constexpr std::size_t beam_width = 64;

bool better_candidate(const Candidate &lhs, const Candidate &rhs) {
    if (lhs.completion != rhs.completion) return !lhs.completion;
    if (lhs.abbreviated != rhs.abbreviated) return !lhs.abbreviated;
    if (lhs.score != rhs.score) return lhs.score > rhs.score;
    return lhs.text < rhs.text;
}

void offer_candidate(std::vector<Candidate> &paths, Candidate candidate) {
    // Ambiguous initials produce many lower-ranked paths. A sorted full beam
    // cannot improve with a candidate no better than its last entry, including
    // any duplicate already in that beam. Avoid scanning all 64 texts for it.
    if (paths.size() == beam_width && !better_candidate(candidate, paths.back())) return;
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
            if (match.abbreviated) score -= 2.0;
            if (match.completion) {
                const auto missing_letters = word.letters.size() - (match.end - start);
                score -= 2.0 + static_cast<double>(missing_letters) * 0.25;
            }
            for (const auto &prefix : paths[start]) {
                if (prefix.text.size() + word.text.size() > max_text_bytes) continue;
                offer_candidate(paths[match.end],
                                {prefix.text + std::string(word.text), prefix.score + score, match.completion, 0,
                                 prefix.abbreviated || match.abbreviated});
            }
        }
    }
    auto result = std::move(paths.back());
    if (user_) {
        for (const auto &learned : user_->lookup(raw)) {
            // English learning is consumed only by the optional English
            // provider, including when mixed candidates are disabled later.
            if (!english_key(learned.text).empty()) continue;
            const double bonus = 8.0 * std::log1p(static_cast<double>(learned.count));
            const auto existing = std::find_if(result.begin(), result.end(), [&](const Candidate &candidate) {
                return candidate.text == learned.text;
            });
            if (existing != result.end()) {
                existing->score += bonus;
                // Explicit personal choices may override the default full-
                // spelling preference, including a chosen abbreviated phrase.
                existing->abbreviated = false;
            } else result.push_back({learned.text, -6.0 + bonus, false});
        }
        std::sort(result.begin(), result.end(), better_candidate);
    }
    if (result.size() > limit) result.resize(limit);
    for (auto &candidate : result) candidate.consumed = raw.size();
    return result;
}

std::vector<Candidate> Decoder::candidates(std::string_view raw, std::size_t limit) const {
    limit = std::min(limit, max_candidates);
    auto result = decode(raw, limit);
    const auto input = parse_pinyin_input(raw);
    if (!input || limit == 0) return result;
    struct Prefix {
        Candidate candidate;
        bool abbreviated;
    };
    std::vector<Prefix> prefixes;
    for (const auto &match : dictionary_.matches(*input, 0)) {
        if (match.completion || match.end == input->letters.size()) continue;
        const auto word = dictionary_.word(match.word_index);
        std::size_t consumed = 0, letters = 0;
        while (consumed < raw.size() && letters < match.end) {
            if (raw[consumed] != ' ' && raw[consumed] != '\'') ++letters;
            ++consumed;
        }
        while (consumed < raw.size() && (raw[consumed] == ' ' || raw[consumed] == '\'')) ++consumed;
        const auto duplicate = std::find_if(prefixes.begin(), prefixes.end(), [&](const Prefix &prefix) {
            return prefix.candidate.text == word.text;
        });
        if (duplicate == prefixes.end()) prefixes.push_back({{std::string(word.text), static_cast<double>(word.frequency), false, consumed}, match.abbreviated});
        else if (consumed > duplicate->candidate.consumed ||
                 (consumed == duplicate->candidate.consumed &&
                  ((duplicate->abbreviated && !match.abbreviated) ||
                   (duplicate->abbreviated == match.abbreviated && word.frequency > duplicate->candidate.score)))) {
            // Mixed and full spellings can reach the same visible prefix. The
            // longest match avoids duplicate rows that silently consume less.
            duplicate->candidate.consumed = consumed;
            duplicate->candidate.score = word.frequency;
            duplicate->abbreviated = match.abbreviated;
        }
    }
    std::sort(prefixes.begin(), prefixes.end(), [](const Prefix &a, const Prefix &b) {
        if (a.candidate.consumed != b.candidate.consumed) return a.candidate.consumed > b.candidate.consumed;
        if (a.abbreviated != b.abbreviated) return !a.abbreviated;
        return better_candidate(a.candidate, b.candidate);
    });
    const auto reserve = result.empty() ? limit : std::min({prefixes.size(), std::size_t{8}, limit / 3});
    if (result.size() > limit - reserve) result.resize(limit - reserve);
    const auto available = std::min(prefixes.size(), limit - result.size());
    for (std::size_t i = 0; i < available; ++i) result.push_back(std::move(prefixes[i].candidate));
    if (english_) blend_english(raw, result, limit);
    return result;
}

}  // namespace spinel::ime
