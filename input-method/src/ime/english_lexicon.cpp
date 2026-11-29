#include "english_lexicon.hpp"
#include <algorithm>
#include <charconv>
#include <fstream>
#include <map>

namespace spinel::ime {
std::string english_key(std::string_view text) {
    if (text.size() < 2 || text.size() > max_input_bytes) return {};
    std::string key;
    for (char letter : text) {
        if (letter >= 'A' && letter <= 'Z') letter += 'a' - 'A';
        if (letter < 'a' || letter > 'z') return {};
        key += letter;
    }
    return key;
}
std::string english_spelling(std::string_view input, std::string_view canonical) {
    std::string text(canonical);
    if (std::all_of(input.begin(), input.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) {
        for (char &letter : text) if (letter >= 'a' && letter <= 'z') letter -= 'a' - 'A';
    } else if (!input.empty() && input.front() >= 'A' && input.front() <= 'Z' &&
               std::all_of(text.begin(), text.end(), [](char c) { return c >= 'a' && c <= 'z'; })) {
        text.front() -= 'a' - 'A';
    }
    return text;
}
DictionaryLoadResult EnglishLexicon::load(std::istream &input) {
    DictionaryLoadResult result;
    std::map<std::string, Entry> words;
    std::size_t bytes = 0, line_number = 0;
    const auto fail = [&](const char *error) { result.error = error; result.error_line = line_number; return result; };
    for (std::string line; std::getline(input, line);) {
        ++line_number; bytes += line.size() + 1;
        if (bytes > 4 * 1024 * 1024 || line.size() > 512) return fail("English lexicon exceeds size limit");
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const auto tab = line.find('\t');
        const auto text = line.substr(0, tab);
        const auto key = english_key(text);
        if (key.empty() || text.size() > 64) return fail("English word must contain 2..64 ASCII letters");
        std::uint32_t priority = 1000;
        if (tab != std::string::npos) {
            const auto number = std::string_view(line).substr(tab + 1);
            const auto parsed = std::from_chars(number.data(), number.data() + number.size(), priority);
            if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size() || !priority || priority > 1000000000)
                return fail("Invalid English word priority");
        }
        auto [found, added] = words.try_emplace(key, Entry{key, text, priority});
        if (!added) { ++result.duplicates; if (priority > found->second.priority) found->second = {key, text, priority}; }
        if (words.size() > 50000) return fail("Too many English words");
    }
    if (input.bad()) return fail("Cannot read English lexicon");
    if (words.empty()) return fail("English lexicon is empty");
    std::vector<Entry> next;
    next.reserve(words.size());
    for (auto &[key, word] : words) next.push_back(std::move(word));
    words_ = std::move(next); result.ok = true; result.entries = words_.size(); return result;
}
DictionaryLoadResult EnglishLexicon::load_file(const std::filesystem::path &path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || std::filesystem::file_size(path, error) > 4 * 1024 * 1024 || error)
        return {false, 0, 0, 0, 0, "Invalid English lexicon file or size"};
    std::ifstream input(path);
    if (!input) return {false, 0, 0, 0, 0, "Cannot open English lexicon"};
    return load(input);
}
std::vector<EnglishMatch> EnglishLexicon::lookup(std::string_view raw, bool complete, std::size_t limit) const {
    const auto key = english_key(raw);
    if (key.empty() || !limit) return {};
    const auto first = std::lower_bound(words_.begin(), words_.end(), key, [](const Entry &entry, const auto &key) { return entry.key < key; });
    if (first != words_.end() && first->key == key) return {{english_spelling(raw, first->text), first->priority, false}};
    if (!complete || key.size() < 3) return {};
    std::vector<EnglishMatch> result;
    std::size_t scanned = 0;
    for (auto it = first; it != words_.end() && it->key.starts_with(key) && scanned++ < 1024; ++it)
        result.push_back({english_spelling(raw, it->text), it->priority, true});
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        if (a.text.size() != b.text.size()) return a.text.size() < b.text.size();
        return a.text < b.text;
    });
    if (result.size() > std::min(limit, std::size_t{3})) result.resize(std::min(limit, std::size_t{3}));
    return result;
}
}
