#include "ime/decoder.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sys/resource.h>

int main(int argc, char **argv) {
    if (argc != 3) { std::cerr << "Usage: spinel-ime-benchmark DICTIONARY.spindict CORPUS.tsv\n"; return 2; }
    using Clock = std::chrono::steady_clock;
    spinel::ime::Dictionary dictionary;
    const auto started = Clock::now();
    const auto loaded = dictionary.load_binary(argv[1]);
    if (!loaded.ok) { std::cerr << loaded.error << '\n'; return 1; }
    const auto load_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started).count();
    std::vector<std::pair<std::string, std::string>> corpus;
    std::ifstream source(argv[2]);
    for (std::string line; std::getline(source, line);) {
        if (line.empty() || line.front() == '#') continue;
        const auto tab = line.find('\t');
        if (tab == std::string::npos || corpus.size() == 10000 || !spinel::ime::parse_pinyin_input(line.substr(0, tab))) {
            std::cerr << "Invalid benchmark corpus\n"; return 2;
        }
        corpus.emplace_back(line.substr(0, tab), line.substr(tab + 1));
    }
    if (source.bad() || corpus.empty()) { std::cerr << "Cannot read corpus\n"; return 2; }
    const spinel::ime::Decoder decoder(dictionary);
    std::size_t correct = 0;
    for (const auto &[query, expected] : corpus) {
        const auto candidates = decoder.decode(query);
        const auto actual = candidates.empty() ? std::string{} : candidates[0].text;
        correct += actual == expected;
        std::cout << (actual == expected ? "OK" : "MISS") << '\t' << query << '\t' << expected << '\t' << actual << '\n';
    }
    std::vector<double> times;
    for (int repeat = 0; repeat < 20; ++repeat) {
        for (const auto &[query, expected] : corpus) {
            const auto start = Clock::now();
            const auto candidates = decoder.decode(query);
            times.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
        }
    }
    std::sort(times.begin(), times.end());
    const auto percentile = [&](double fraction) { return times[static_cast<std::size_t>((times.size() - 1) * fraction)]; };
    std::cout << "entries=" << dictionary.size() << " load_us=" << load_us << " top1=" << correct << '/' << corpus.size()
              << " samples=" << times.size() << " p50_us=" << percentile(.5) << " p95_us=" << percentile(.95)
              << " p99_us=" << percentile(.99) << '\n';
    std::ifstream memory("/proc/self/smaps_rollup");
    for (std::string line; std::getline(memory, line);) {
        if (line.starts_with("Rss:") || line.starts_with("Pss:") || line.starts_with("Private_Clean:") || line.starts_with("Private_Dirty:")) {
            std::cout << line << '\n';
        }
    }
    struct rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) std::cout << "peak_rss_KiB=" << usage.ru_maxrss << '\n';
    return 0;
}
