#include "decoder.hpp"
#include "bigram_model.hpp"
#include "english_lexicon.hpp"
#include "lexicon_import.hpp"

#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

int main(int argc, char **argv) {
    std::vector<std::string> dictionary_paths;
    std::string query;
    std::string binary_path, output_path, english_path, bigram_path;
    std::string import_src, import_format = "auto";
    std::size_t limit = 9;
    bool fuzzy = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--help") {
            std::cout << "Usage: spinel-ime-query (--dictionary TSV | --binary SPINDICT) --query PINYIN [--limit 1..32]\n"
                         "                       [--english-dictionary WORDS.tsv] [--bigram-dictionary BIGRAMS.tsv] [--fuzzy]\n"
                         "       spinel-ime-query --dictionary TSV [--dictionary EXTRA.tsv ...] --compile SPINDICT\n"
                         "       spinel-ime-query --binary BASE_SPINDICT [--dictionary EXTRA.tsv ...] --compile NEW_SPINDICT\n"
                         "       spinel-ime-query --import-pack SRC --output DST.tsv [--format auto|scel|yaml|tsv]\n"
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
        else if (option == "--bigram-dictionary") bigram_path = value;
        else if (option == "--binary") binary_path = value;
        else if (option == "--compile") output_path = value;
        else if (option == "--import-pack") import_src = value;
        else if (option == "--output") output_path = value;
        else if (option == "--format") import_format = value;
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
    if (!import_src.empty()) {
        if (output_path.empty()) {
            std::cerr << "Supply --output DST.tsv with --import-pack\n";
            return 2;
        }
        const auto res = spinel::ime::import_lexicon_file(import_src, output_path, import_format);
        if (!res.ok) {
            std::cerr << res.error << '\n';
            return 1;
        }
        std::cout << "OK\t" << res.imported << '\t' << res.skipped << '\t' << res.format << '\t' << res.title << '\n';
        return 0;
    }
    if ((dictionary_paths.empty() && binary_path.empty()) ||
        (output_path.empty() && !spinel::ime::parse_pinyin_input(query))) {
        std::cerr << "Supply --dictionary FILE or --binary FILE, and --query with 1..128 ASCII pinyin characters\n";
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
        spinel::ime::DictionaryLoadResult loaded;
        if (!binary_path.empty() && !streams.empty()) {
            loaded = dictionary.load_with_base(binary_path, streams);
        } else if (binary_path.empty()) {
            loaded = dictionary.load(streams);
        } else {
            loaded = dictionary.load_binary(binary_path);
        }
        if (!loaded.ok) {
            const std::string &src = (!binary_path.empty() && (streams.empty() || loaded.error_line == 0))
                ? binary_path
                : dictionary_paths[std::min(loaded.error_source, dictionary_paths.size() - 1)];
            std::cerr << src << ':' << loaded.error_line << ": " << loaded.error << '\n';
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
            const auto eng_loaded = english.load_file(english_path);
            if (!eng_loaded.ok) { std::cerr << eng_loaded.error << '\n'; return 1; }
        }
        spinel::ime::BigramModel bigrams;
        if (!bigram_path.empty()) {
            const auto bg_loaded = bigrams.load_file(bigram_path);
            if (!bg_loaded.ok) { std::cerr << bg_loaded.error << '\n'; return 1; }
        }
        const spinel::ime::Decoder decoder(
            dictionary, nullptr,
            english_path.empty() ? nullptr : &english,
            fuzzy,
            bigram_path.empty() ? nullptr : &bigrams);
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
