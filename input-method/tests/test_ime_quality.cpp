#include "ime/decoder.hpp"
#include "ime/english_lexicon.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <sstream>

// Hand-written daily-use examples for the bundled dictionary, not a general
// accuracy benchmark. Check the actual candidate list shown by Session.
int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) return 2;
    spinel::ime::Dictionary dictionary;
    const auto loaded = dictionary.load_binary(argv[1]);
    if (!loaded.ok) { std::cerr << loaded.error << '\n'; return 1; }
    std::ifstream source(argv[2]);
    spinel::ime::EnglishLexicon english;
    if (argc == 4 && !english.load_file(argv[3]).ok) return 2;
    const spinel::ime::Decoder decoder(dictionary, nullptr, argc == 4 ? &english : nullptr);
    std::size_t total = 0, failures = 0, top1 = 0;
    for (std::string line; std::getline(source, line);) {
        if (line.empty() || line.front() == '#') continue;
        std::istringstream row(line);
        std::string kind, query, expected, limit;
        if (!std::getline(row, kind, '\t') || !std::getline(row, query, '\t') ||
            !std::getline(row, expected, '\t') || !std::getline(row, limit)) return 2;
        std::size_t rank_limit = 0;
        const auto parsed = std::from_chars(limit.data(), limit.data() + limit.size(), rank_limit);
        if (parsed.ec != std::errc{} || parsed.ptr != limit.data() + limit.size() ||
            !rank_limit || rank_limit > spinel::ime::max_candidates || !spinel::ime::parse_pinyin_input(query)) return 2;
        const auto choices = decoder.candidates(query);
        const auto found = std::find_if(choices.begin(), choices.end(), [&](const auto &candidate) {
            return candidate.text == expected && candidate.consumed == query.size() && !candidate.completion;
        });
        const auto rank = found == choices.end() ? 0 : static_cast<std::size_t>(found - choices.begin()) + 1;
        ++total; top1 += rank == 1;
        const bool ok = rank && rank <= rank_limit;
        failures += !ok;
        std::cout << (ok ? "PASS" : "FAIL") << '\t' << kind << '\t' << query << '\t' << expected
                  << "\trank=" << rank << "\tlimit=" << rank_limit << '\n';
    }
    if (source.bad() || !total) return 2;
    std::cout << "Daily corpus: " << total - failures << '/' << total << " within rank; top1=" << top1 << '/' << total << '\n';
    return failures ? 1 : 0;
}
