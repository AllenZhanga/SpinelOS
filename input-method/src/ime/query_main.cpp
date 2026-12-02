#include "decoder.hpp"
#include "english_lexicon.hpp"

#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

int main(int argc, char **argv) {
    std::vector<std::string> dictionary_paths;
    std::string query;
    std::string binary_path, output_path, english_path;
    std::size_t limit = 9;
    bool fuzzy = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--help") {
            std::cout << "Usage: spinel-ime-query (--dictionary TSV | --binary SPINDICT) --query PINYIN [--limit 1..32]\n"
                         "                       [--english-dictionary WORDS.tsv] [--fuzzy]\n"
                         "       spinel-ime-query --dictionary TSV --compile SPINDICT\n"
                         "       spinel-ime-query --binary OLD_SPINDICT --compile NEW_SPINDICT\n"
                         "Dictionary rows contain word, spaced pinyin and optional integer frequency, separated by tabs.\n";
            return 0;
        }
        if (option == "--fuzzy") { fuzzy = true; continue; }
        if (i + 1 == argc) {
            std::cerr << "Missing value for " << option << '\n';
            return 2;
        }
        const std::string_view value(argv[++i]);
        if (option == "--dictionary") dictionary_paths.emplace_back(value);
        else if (option == "--english-dictionary") english_path = value;
        else if (option == "--binary") binary_path = value;
        else if (option == "--compile") output_path = value;
        else if (option == "--query") query = value;
        else if (option == "--limit") {
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), limit);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                limit == 0 || limit > spinel::ime::max_candidates) {
                std::cerr << "Candidate limit must be between 1 and 32\n";
                return 2;
            }
        } else {
            std::cerr << "Unknown option " << option << '\n';
            return 2;
        }
    }
    if ((dictionary_paths.empty() == binary_path.empty()) ||
        (output_path.empty() && !spinel::ime::parse_pinyin_input(query))) {
        std::cerr << "Supply --dictionary FILE and --query with 1..128 ASCII pinyin characters\n";
        return 2;
    }
    std::vector<std::ifstream> files;
    std::vector<std::istream *> streams;
    files.reserve(dictionary_paths.size());
    for (const auto &path : dictionary_paths) {
        files.emplace_back(path, std::ios::binary);
        if (!files.back()) { std::cerr << "Cannot open dictionary " << path << '\n'; return 1; }
        streams.push_back(&files.back());
    }
    try {
        spinel::ime::Dictionary dictionary;
        const auto loaded = binary_path.empty() ? dictionary.load(streams) : dictionary.load_binary(binary_path);
        if (!loaded.ok) {
            std::cerr << (binary_path.empty() ? dictionary_paths[loaded.error_source] : binary_path) << ':' << loaded.error_line << ": " << loaded.error << '\n';
            return 1;
        }
        if (!output_path.empty()) {
            std::string error;
            if (!dictionary.save_binary(output_path, error)) { std::cerr << error << '\n'; return 1; }
            std::cerr << "Compiled " << dictionary.size() << " entries to " << output_path << '\n';
            if (query.empty()) return 0;
        }
        spinel::ime::EnglishLexicon english;
        if (!english_path.empty()) {
            const auto loaded = english.load_file(english_path);
            if (!loaded.ok) { std::cerr << loaded.error << '\n'; return 1; }
        }
        const spinel::ime::Decoder decoder(dictionary, nullptr, english_path.empty() ? nullptr : &english, fuzzy);
        const auto start = std::chrono::steady_clock::now();
        const auto candidates = english_path.empty() ? decoder.decode(query, limit) : decoder.candidates(query, limit);
        const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        std::cerr << "Loaded " << loaded.entries << " entries, merged " << loaded.duplicates
                  << " duplicates; query " << duration.count() << " us\n";
        std::size_t index = 0;
        for (const auto &candidate : candidates) {
            std::cout << ++index << '\t' << candidate.text << '\t' << candidate.score;
            if (candidate.completion) std::cout << "\tcompletion";
            if (candidate.english) std::cout << "\tenglish";
            std::cout << '\n';
        }
        return candidates.empty() ? 3 : 0;
    } catch (const std::exception &error) {
        std::cerr << "Unable to query dictionary: " << error.what() << '\n';
        return 1;
    }
}
