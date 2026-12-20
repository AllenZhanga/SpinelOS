#include "decoder.hpp"
#include "bigram_model.hpp"
#include "user_dictionary.hpp"
#include "english_lexicon.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

namespace spinel::ime {
namespace {

constexpr std::size_t beam_width = 64;
constexpr std::size_t completion_beam_width = 16;

struct Path {
    Candidate candidate;
    std::uint16_t segments = 0;
    bool corrected = false;
    std::string_view last_word{};
    bool exact_single() const {
        return segments == 1 && !candidate.abbreviated && !candidate.completion && !corrected;
    }
};

bool better_candidate(const Candidate &lhs, const Candidate &rhs) {
    if (lhs.completion != rhs.completion) return !lhs.completion;
    if (lhs.abbreviated != rhs.abbreviated) return !lhs.abbreviated;
    if (lhs.score != rhs.score) return lhs.score > rhs.score;
    return lhs.text < rhs.text;
}

bool better_path(const Path &lhs, const Path &rhs) {
    if (lhs.candidate.completion != rhs.candidate.completion) return !lhs.candidate.completion;
    if (lhs.exact_single() != rhs.exact_single()) return lhs.exact_single();
    if (lhs.candidate.score != rhs.candidate.score) return lhs.candidate.score > rhs.candidate.score;
    if (lhs.candidate.abbreviated != rhs.candidate.abbreviated) return !lhs.candidate.abbreviated;
    return lhs.candidate.text < rhs.candidate.text;
}

void offer_path(std::vector<Path> &paths, Path path, std::size_t max_beam = beam_width) {
    // Ambiguous initials produce many lower-ranked paths. A sorted full beam
    // cannot improve with a candidate no better than its last entry, including
    // any duplicate already in that beam. Avoid scanning all entries for it.
    if (paths.size() == max_beam && !better_path(path, paths.back())) return;
    auto duplicate = std::find_if(paths.begin(), paths.end(), [&](const Path &existing) {
        return existing.candidate.text == path.candidate.text;
    });
    if (duplicate != paths.end()) {
        if (!better_path(path, *duplicate)) return;
        paths.erase(duplicate);
    }
    const auto position = std::lower_bound(paths.begin(), paths.end(), path, better_path);
    paths.insert(position, std::move(path));
    if (paths.size() > max_beam) paths.pop_back();
}

bool has_char(std::string_view set, char ch) {
    return set.find(ch) != std::string_view::npos;
}

bool crosses_boundary(const PinyinInput &input, std::size_t begin, std::size_t end) {
    const auto next = std::upper_bound(input.boundaries.begin(), input.boundaries.end(), begin);
    return next != input.boundaries.end() && *next < end;
}

PinyinInput normalize_pinyin_typos(const PinyinInput &input, int &edits) {
    edits = 0;
    const auto &letters = input.letters;
    const auto n = letters.size();
    std::string out;
    out.reserve(n);
    std::vector<std::size_t> new_pos(n + 1, 0);
    std::size_t i = 0;
    while (i < n) {
        new_pos[i] = out.size();
        // 1. [aeio]gn -> [aeio]ng (e.g., zhognguo -> zhongguo, fagnfa -> fangfa)
        if (i + 2 < n && has_char("aeio", letters[i]) && letters[i + 1] == 'g' && letters[i + 2] == 'n' &&
            !crosses_boundary(input, i, i + 3)) {
            out += letters[i];
            out += "ng";
            new_pos[i + 1] = out.size() - 2;
            new_pos[i + 2] = out.size() - 1;
            i += 3;
            ++edits;
            continue;
        }
        // 2. [jqxy]v -> [jqxy]u (e.g., xvexi -> xuexi, qve -> que)
        if (i + 1 < n && has_char("jqxy", letters[i]) && letters[i + 1] == 'v' &&
            !crosses_boundary(input, i, i + 2)) {
            out += letters[i];
            out += 'u';
            new_pos[i + 1] = out.size() - 1;
            i += 2;
            ++edits;
            continue;
        }
        // 3. Consonant + uei/iou/uen -> + ui/iu/un
        if (i + 3 < n && !crosses_boundary(input, i, i + 4)) {
            if (has_char("dtgkhzcsr", letters[i]) && letters[i + 1] == 'u' && letters[i + 2] == 'e' && letters[i + 3] == 'i') {
                out += letters[i];
                out += "ui";
                new_pos[i + 1] = out.size() - 2;
                new_pos[i + 2] = out.size() - 1;
                new_pos[i + 3] = out.size() - 1;
                i += 4;
                ++edits;
                continue;
            }
            if (has_char("lnjqxdm", letters[i]) && letters[i + 1] == 'i' && letters[i + 2] == 'o' && letters[i + 3] == 'u') {
                out += letters[i];
                out += "iu";
                new_pos[i + 1] = out.size() - 2;
                new_pos[i + 2] = out.size() - 1;
                new_pos[i + 3] = out.size() - 1;
                i += 4;
                ++edits;
                continue;
            }
            if (has_char("dtlgkhzcsrjqxy", letters[i]) && letters[i + 1] == 'u' && letters[i + 2] == 'e' && letters[i + 3] == 'n') {
                out += letters[i];
                out += "un";
                new_pos[i + 1] = out.size() - 2;
                new_pos[i + 2] = out.size() - 1;
                new_pos[i + 3] = out.size() - 1;
                i += 4;
                ++edits;
                continue;
            }
        }
        out += letters[i++];
    }
    new_pos[n] = out.size();
    PinyinInput normalized;
    normalized.letters = std::move(out);
    for (const auto boundary : input.boundaries) {
        const auto mapped = new_pos[std::min(boundary, n)];
        if (mapped > 0 && mapped < normalized.letters.size() &&
            (normalized.boundaries.empty() || normalized.boundaries.back() != mapped)) {
            normalized.boundaries.push_back(mapped);
        }
    }
    return normalized;
}

struct FuzzyVariant {
    std::string syllable;
    int edits = 0;
};

std::vector<FuzzyVariant> fuzzy_syllable_variants(std::string_view syllable) {
    std::vector<std::pair<std::string, int>> init_forms;
    init_forms.emplace_back(std::string(syllable), 0);
    auto add_init = [&](std::string candidate) {
        if (candidate != syllable) init_forms.emplace_back(std::move(candidate), 1);
    };
    if (syllable.starts_with("zh") || syllable.starts_with("ch") || syllable.starts_with("sh")) {
        add_init(std::string(1, syllable[0]) + std::string(syllable.substr(2)));
    } else if (!syllable.empty() && (syllable[0] == 'z' || syllable[0] == 'c' || syllable[0] == 's')) {
        add_init(std::string(1, syllable[0]) + "h" + std::string(syllable.substr(1)));
    } else if (!syllable.empty() && syllable[0] == 'l') {
        add_init("n" + std::string(syllable.substr(1)));
    } else if (!syllable.empty() && syllable[0] == 'n' && syllable.size() > 1) {
        add_init("l" + std::string(syllable.substr(1)));
    }

    std::vector<FuzzyVariant> result;
    auto offer = [&](std::string candidate, int edits) {
        if (edits == 0 || candidate == syllable || !valid_pinyin_syllable(candidate)) return;
        for (auto &existing : result) {
            if (existing.syllable == candidate) {
                existing.edits = std::min(existing.edits, edits);
                return;
            }
        }
        result.push_back({std::move(candidate), edits});
    };

    for (const auto &[form, base_edits] : init_forms) {
        offer(form, base_edits);
        if (form.ends_with("ang") || form.ends_with("eng") || form.ends_with("ing")) {
            offer(form.substr(0, form.size() - 1), base_edits + 1);
        } else if (form.ends_with("an") || form.ends_with("en") || form.ends_with("in")) {
            offer(form + "g", base_edits + 1);
        }
    }
    return result;
}

void run_dp(const Dictionary &dictionary, const BigramModel *bigrams, std::string_view context,
            const PinyinInput &input, double log_mass,
            double score_offset, bool force_corrected, bool fuzzy_pinyin,
            std::vector<std::vector<Path>> &paths, std::vector<Path> &completion_paths) {
    const auto n = input.letters.size();
    std::vector<std::vector<std::size_t>> syl_edges;
    if (fuzzy_pinyin) {
        syl_edges.resize(n);
        for (std::size_t pos = 0; pos < n; ++pos) {
            const auto max_len = std::min<std::size_t>(6, n - pos);
            for (std::size_t len = 1; len <= max_len; ++len) {
                if (crosses_boundary(input, pos, pos + len)) break;
                if (valid_pinyin_syllable(std::string_view(input.letters).substr(pos, len))) {
                    syl_edges[pos].push_back(pos + len);
                }
            }
        }
    }

    for (std::size_t start = 0; start < n; ++start) {
        if (paths[start].empty()) continue;
        const auto matches = dictionary.matches(input, start);
        for (const auto &match : matches) {
            const auto &word = dictionary.word(match.word_index);
            double score = std::log(static_cast<double>(word.frequency) + 1.0) - log_mass + score_offset;
            if (match.abbreviated) score -= 2.0;
            if (match.completion) {
                const auto missing_letters = word.letters.size() - (match.end - start);
                score -= 2.0 + static_cast<double>(missing_letters) * 0.25;
            }
            for (const auto &prefix : paths[start]) {
                if (prefix.candidate.text.size() + word.text.size() > max_text_bytes) continue;
                const std::string_view prev = (start == 0) ? context : prefix.last_word;
                const double bg_bonus = (bigrams && !prev.empty()) ? bigrams->bonus(prev, word.text) : 0.0;
                Path next{
                    {prefix.candidate.text + std::string(word.text), prefix.candidate.score + score + bg_bonus, match.completion, 0,
                     prefix.candidate.abbreviated || match.abbreviated},
                    static_cast<std::uint16_t>(prefix.segments + 1),
                    prefix.corrected || force_corrected,
                    word.text};
                if (match.completion && match.end == n) {
                    offer_path(completion_paths, std::move(next), completion_beam_width);
                } else {
                    offer_path(paths[match.end], std::move(next), beam_width);
                }
            }
        }

        if (fuzzy_pinyin) {
            std::size_t fuzzy_queries = 0;
            std::string variant_query;
            auto walk_fuzzy = [&](auto &self, std::size_t pos, int depth, int edits) -> void {
                if (fuzzy_queries >= 32 || depth == 4 || pos == n) return;
                for (const auto next_pos : syl_edges[pos]) {
                    if (fuzzy_queries >= 32) break;
                    const auto syl = std::string_view(input.letters).substr(pos, next_pos - pos);
                    const auto saved_len = variant_query.size();
                    if (edits > 0) {
                        variant_query.append(syl);
                        if (++fuzzy_queries <= 32) {
                            const auto indices = dictionary.exact_words(variant_query, 8);
                            for (const auto word_index : indices) {
                                const auto word = dictionary.word(word_index);
                                const double score = std::log(static_cast<double>(word.frequency) + 1.0) - log_mass +
                                    score_offset - 2.5 * static_cast<double>(edits);
                                for (const auto &prefix : paths[start]) {
                                    if (prefix.candidate.text.size() + word.text.size() > max_text_bytes) continue;
                                    const std::string_view prev = (start == 0) ? context : prefix.last_word;
                                    const double bg_bonus = (bigrams && !prev.empty()) ? bigrams->bonus(prev, word.text) : 0.0;
                                    offer_path(paths[next_pos], Path{
                                        {prefix.candidate.text + std::string(word.text), prefix.candidate.score + score + bg_bonus, false, 0,
                                         prefix.candidate.abbreviated},
                                        static_cast<std::uint16_t>(prefix.segments + 1),
                                        true, word.text}, beam_width);
                                }
                            }
                        }
                        self(self, next_pos, depth + 1, edits);
                        variant_query.resize(saved_len);
                    } else {
                        variant_query.append(syl);
                        self(self, next_pos, depth + 1, 0);
                        variant_query.resize(saved_len);
                    }
                    const auto variants = fuzzy_syllable_variants(syl);
                    for (const auto &var : variants) {
                        if (fuzzy_queries >= 32) break;
                        const int next_edits = edits + var.edits;
                        if (next_edits > 2) continue;
                        variant_query.resize(saved_len);
                        variant_query.append(var.syllable);
                        if (++fuzzy_queries <= 32) {
                            const auto indices = dictionary.exact_words(variant_query, 8);
                            for (const auto word_index : indices) {
                                const auto word = dictionary.word(word_index);
                                const double score = std::log(static_cast<double>(word.frequency) + 1.0) - log_mass +
                                    score_offset - 2.5 * static_cast<double>(next_edits);
                                for (const auto &prefix : paths[start]) {
                                    if (prefix.candidate.text.size() + word.text.size() > max_text_bytes) continue;
                                    const std::string_view prev = (start == 0) ? context : prefix.last_word;
                                    const double bg_bonus = (bigrams && !prev.empty()) ? bigrams->bonus(prev, word.text) : 0.0;
                                    offer_path(paths[next_pos], Path{
                                        {prefix.candidate.text + std::string(word.text), prefix.candidate.score + score + bg_bonus, false, 0,
                                         prefix.candidate.abbreviated},
                                        static_cast<std::uint16_t>(prefix.segments + 1),
                                        true, word.text}, beam_width);
                                }
                            }
                        }
                        self(self, next_pos, depth + 1, next_edits);
                    }
                    variant_query.resize(saved_len);
                }
            };
            walk_fuzzy(walk_fuzzy, start, 0, 0);
        }
    }
}

}  // namespace

std::vector<Candidate> Decoder::decode_internal(std::string_view raw, std::size_t limit,
                                                bool promote_single_completion,
                                                std::string_view context) const {
    const auto input = parse_pinyin_input(raw);
    if (!input || dictionary_.size() == 0 || limit == 0) return {};
    limit = std::min(limit, max_candidates);
    const double log_mass = std::log(static_cast<double>(dictionary_.total_frequency()) +
                                     static_cast<double>(dictionary_.size()));

    std::vector<std::vector<Path>> paths(input->letters.size() + 1);
    paths[0].push_back({});
    std::vector<Path> completion_paths;
    run_dp(dictionary_, bigrams_, context, *input, log_mass, 0.0, false, fuzzy_pinyin_, paths, completion_paths);

    int typo_edits = 0;
    const auto normalized = normalize_pinyin_typos(*input, typo_edits);
    if (typo_edits > 0 && !normalized.letters.empty()) {
        std::vector<std::vector<Path>> norm_paths(normalized.letters.size() + 1);
        norm_paths[0].push_back({});
        std::vector<Path> norm_completions;
        run_dp(dictionary_, bigrams_, context, normalized, log_mass, -1.5 * static_cast<double>(typo_edits), true, fuzzy_pinyin_,
               norm_paths, norm_completions);
        for (auto &path : norm_paths.back()) offer_path(paths.back(), std::move(path), beam_width);
        for (auto &path : norm_completions) offer_path(completion_paths, std::move(path), completion_beam_width);
    }

    if (promote_single_completion && input->letters.size() >= 4) {
        const auto associated = dictionary_.prefix_completions(*input, 8);
        for (const auto idx : associated) {
            const auto word = dictionary_.word(idx);
            const auto extra_letters = word.letters.size() > input->letters.size()
                ? (word.letters.size() - input->letters.size())
                : std::size_t{0};
            const double bg_bonus = (bigrams_ && !context.empty()) ? bigrams_->bonus(context, word.text) : 0.0;
            const double score = std::log(static_cast<double>(word.frequency) + 1.0) - log_mass -
                2.5 - 0.15 * static_cast<double>(extra_letters) + bg_bonus;
            offer_path(completion_paths, Path{{std::string(word.text), score, true}, 1, false, word.text},
                       completion_beam_width);
        }
    }

    auto result = std::move(paths.back());
    if (user_) {
        for (const auto &learned : user_->lookup(raw)) {
            // English learning is consumed only by the optional English
            // provider, including when mixed candidates are disabled later.
            if (!english_key(learned.text).empty()) continue;
            const double bonus = 8.0 * std::log1p(static_cast<double>(learned.count));
            const auto existing = std::find_if(result.begin(), result.end(), [&](const Path &path) {
                return path.candidate.text == learned.text;
            });
            if (existing != result.end()) {
                existing->candidate.score += bonus;
                // Explicit personal choices may override the default full-
                // spelling preference, including a chosen abbreviated phrase.
                existing->candidate.abbreviated = false;
                existing->corrected = false;
                existing->segments = 1;
            } else {
                result.push_back({{learned.text, -6.0 + bonus, false}, 1, false});
            }
        }
        std::sort(result.begin(), result.end(), better_path);
    }

    // Deduplicate completion paths against non-completion paths.
    completion_paths.erase(std::remove_if(completion_paths.begin(), completion_paths.end(), [&](const Path &comp) {
        return std::any_of(result.begin(), result.end(), [&](const Path &exact) {
            return exact.candidate.text == comp.candidate.text;
        });
    }), completion_paths.end());

    const auto reserve_comp = result.empty() ? limit : std::min<std::size_t>(completion_paths.size(), std::min<std::size_t>(4, limit / 3));
    if (result.size() > limit - reserve_comp) result.resize(limit - reserve_comp);
    const auto comp_take = std::min(completion_paths.size(), limit - result.size());
    for (std::size_t i = 0; i < comp_take; ++i) result.push_back(std::move(completion_paths[i]));

    if (promote_single_completion && !result.empty()) {
        const bool has_exact_single = std::any_of(result.begin(), result.end(), [](const Path &path) {
            return path.exact_single();
        });
        if (!has_exact_single) {
            const double top_score = result.front().candidate.score;
            const auto should_promote = [&](const Path &path) {
                return path.segments == 1 && path.candidate.completion && path.candidate.score > top_score;
            };
            if (std::any_of(result.begin(), result.end(), should_promote)) {
                std::stable_partition(result.begin(), result.end(), should_promote);
            }
        }
    }

    std::vector<Candidate> output;
    output.reserve(result.size());
    for (auto &path : result) {
        path.candidate.consumed = raw.size();
        output.push_back(std::move(path.candidate));
    }
    return output;
}

std::vector<Candidate> Decoder::decode(std::string_view raw, std::size_t limit, std::string_view context) const {
    return decode_internal(raw, limit, false, context);
}

std::vector<Candidate> Decoder::candidates(std::string_view raw, std::size_t limit, std::string_view context) const {
    limit = std::min(limit, max_candidates);
    const auto input = parse_pinyin_input(raw);
    if (!input || limit == 0) return {};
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
    const auto reserve = prefixes.empty() ? std::size_t{0} : std::min({prefixes.size(), std::size_t{8}, limit / 3});
    auto result = decode_internal(raw, limit - reserve, true, context);
    if (result.empty()) result = decode_internal(raw, limit, true, context);
    const auto available = std::min(prefixes.size(), limit - result.size());
    for (std::size_t i = 0; i < available; ++i) result.push_back(std::move(prefixes[i].candidate));
    if (english_) blend_english(raw, result, limit);
    return result;
}

}  // namespace spinel::ime
