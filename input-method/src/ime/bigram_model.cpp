#include "bigram_model.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>

namespace spinel::ime {
namespace {

constexpr std::size_t max_bigram_bytes = 4 * 1024 * 1024;
constexpr std::size_t max_bigram_pairs = 200000;
constexpr std::size_t max_session_pairs = 2048;

std::string_view trim_bigram(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

}  // namespace

std::string BigramModel::make_key(std::string_view prev, std::string_view next) {
    std::string key;
    key.reserve(prev.size() + 1 + next.size());
    key.append(prev);
    key.push_back('\t');
    key.append(next);
    return key;
}

DictionaryLoadResult BigramModel::load(std::istream &input) {
    DictionaryLoadResult result;
    std::unordered_map<std::string, std::uint32_t> next_weights;
    std::size_t bytes = 0;
    std::size_t line_number = 0;
    const auto fail = [&](const char *error) {
        result.error = error;
        result.error_line = line_number;
        return result;
    };

    for (std::string line; std::getline(input, line);) {
        ++line_number;
        bytes += line.size() + 1;
        if (bytes > max_bigram_bytes || line.size() > 1024) {
            return fail("Bigram model exceeds size limit");
        }
        std::string_view view(line);
        if (line_number == 1 && view.starts_with("\xef\xbb\xbf")) view.remove_prefix(3);
        view = trim_bigram(view);
        if (view.empty() || view.front() == '#') continue;

        const auto first_tab = view.find('\t');
        if (first_tab == std::string_view::npos) return fail("Bigram row requires prev and next separated by tab");
        const auto second_tab = view.find('\t', first_tab + 1);
        if (second_tab != std::string_view::npos && view.find('\t', second_tab + 1) != std::string_view::npos) {
            return fail("Bigram row has more than three columns");
        }
        const auto prev = trim_bigram(view.substr(0, first_tab));
        const auto next = trim_bigram(view.substr(first_tab + 1, second_tab - first_tab - 1));
        if (!valid_dictionary_text(prev) || !valid_dictionary_text(next)) {
            return fail("Bigram word is invalid UTF-8 or empty");
        }
        std::uint32_t weight = 10;
        if (second_tab != std::string_view::npos) {
            const auto num = trim_bigram(view.substr(second_tab + 1));
            if (!num.empty()) {
                const auto parsed = std::from_chars(num.data(), num.data() + num.size(), weight);
                if (parsed.ec != std::errc{} || parsed.ptr != num.data() + num.size() || weight == 0) {
                    return fail("Bigram weight must be a positive unsigned 32-bit integer");
                }
            }
        }
        std::string key = make_key(prev, next);
        auto [it, inserted] = next_weights.try_emplace(std::move(key), weight);
        if (!inserted) {
            ++result.duplicates;
            const auto sum = static_cast<std::uint64_t>(it->second) + weight;
            it->second = static_cast<std::uint32_t>(std::min<std::uint64_t>(sum, std::numeric_limits<std::uint32_t>::max()));
        } else if (next_weights.size() > max_bigram_pairs) {
            return fail("Bigram model exceeds maximum pair count");
        }
    }
    if (input.bad()) return fail("Cannot read bigram model");
    if (next_weights.empty()) return fail("Bigram model is empty");

    weights_ = std::move(next_weights);
    result.ok = true;
    result.entries = weights_.size();
    return result;
}

DictionaryLoadResult BigramModel::load_file(const std::filesystem::path &path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec ||
        std::filesystem::file_size(path, ec) > max_bigram_bytes || ec) {
        return {false, 0, 0, 0, 0, "Invalid bigram model file or size"};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) return {false, 0, 0, 0, 0, "Cannot open bigram model"};
    return load(input);
}

void BigramModel::record_session_pair(std::string_view prev, std::string_view next) {
    if (prev.empty() || next.empty() || prev.size() > 24 || next.size() > 24) return;
    if (!valid_dictionary_text(prev) || !valid_dictionary_text(next)) return;
    std::string key = make_key(prev, next);
    auto it = session_counts_.find(key);
    if (it != session_counts_.end()) {
        if (it->second < 100000) ++it->second;
        return;
    }
    if (session_counts_.size() >= max_session_pairs && !session_order_.empty()) {
        session_counts_.erase(session_order_.front());
        session_order_.pop_front();
    }
    session_order_.push_back(key);
    session_counts_.emplace(std::move(key), 1u);
}

void BigramModel::clear_session_pairs() {
    session_counts_.clear();
    session_order_.clear();
}

double BigramModel::bonus(std::string_view prev, std::string_view next) const {
    if (prev.empty() || next.empty()) return 0.0;
    if (weights_.empty() && session_counts_.empty()) return 0.0;
    const std::string key = make_key(prev, next);
    double total = 0.0;
    if (auto it = weights_.find(key); it != weights_.end()) {
        total += std::min(4.5, 0.9 + 0.65 * std::log1p(static_cast<double>(it->second)));
    }
    if (auto sit = session_counts_.find(key); sit != session_counts_.end()) {
        total += std::min(2.2, 0.8 + 0.65 * std::log1p(static_cast<double>(sit->second)));
    }
    return std::min(5.0, total);
}

}  // namespace spinel::ime
