#include "decoder.hpp"

#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

int main(int argc, char **argv) {
    std::string dictionary_path;
    std::string query;
    std::size_t limit = 9;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--help") {
            std::cout << "Usage: spinel-ime-query --dictionary FILE --query PINYIN [--limit 1..32]\n"
                         "Dictionary rows contain word, spaced pinyin and optional integer frequency, separated by tabs.\n";
            return 0;
        }
        if (i + 1 == argc) {
            std::cerr << "Missing value for " << option << '\n';
            return 2;
        }
        const std::string_view value(argv[++i]);
        if (option == "--dictionary") dictionary_path = value;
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
    if (dictionary_path.empty() || !spinel::ime::parse_pinyin_input(query)) {
        std::cerr << "Supply --dictionary FILE and --query with 1..128 ASCII pinyin characters\n";
        return 2;
    }
    std::ifstream input(dictionary_path, std::ios::binary);
    if (!input) {
        std::cerr << "Cannot open dictionary " << dictionary_path << '\n';
        return 1;
    }
    try {
        spinel::ime::Dictionary dictionary;
        const auto loaded = dictionary.load(input);
        if (!loaded.ok) {
            std::cerr << dictionary_path << ':' << loaded.error_line << ": " << loaded.error << '\n';
            return 1;
        }
        const spinel::ime::Decoder decoder(dictionary);
        const auto start = std::chrono::steady_clock::now();
        const auto candidates = decoder.decode(query, limit);
        const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        std::cerr << "Loaded " << loaded.entries << " entries, merged " << loaded.duplicates
                  << " duplicates; query " << duration.count() << " us\n";
        std::size_t index = 0;
        for (const auto &candidate : candidates) {
            std::cout << ++index << '\t' << candidate.text << '\t' << candidate.score;
            if (candidate.completion) std::cout << "\tcompletion";
            std::cout << '\n';
        }
        return candidates.empty() ? 3 : 0;
    } catch (const std::exception &error) {
        std::cerr << "Unable to query dictionary: " << error.what() << '\n';
        return 1;
    }
}
