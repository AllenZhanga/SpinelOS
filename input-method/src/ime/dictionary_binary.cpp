#include "dictionary.hpp"
#include "abbreviation_matcher.hpp"
#include "storage.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace spinel::ime {
namespace {

using namespace storage;
constexpr std::array<std::uint8_t, 8> magic = {'S', 'P', 'N', 'I', 'M', 'E', '0', '1'};
constexpr std::size_t header_size = 128, word_size = 36, node_size = 24, edge_size = 12;
constexpr std::uint64_t max_file_size = 1024ull * 1024 * 1024;

std::uint32_t narrow(std::size_t value) {
    if (value > std::numeric_limits<std::uint32_t>::max()) throw std::length_error("dictionary section exceeds 4 GiB");
    return static_cast<std::uint32_t>(value);
}

}  // namespace

// All fields are read bytewise. The format does not depend on struct padding,
// host byte order, alignment, or C++ object lifetimes in mapped storage.
struct MappedDictionary {
    const std::uint8_t *data = nullptr;
    std::size_t length = 0;
    std::uint32_t initial_root = 0;
    std::array<std::uint32_t, 5> counts{};
    std::array<std::uint64_t, 6> offsets{};
    ~MappedDictionary() { if (data) munmap(const_cast<std::uint8_t *>(data), length); }
    const std::uint8_t *record(std::size_t section, std::size_t index, std::size_t stride) const {
        return data + offsets[section] + index * stride;
    }
    std::string_view string(std::uint32_t offset, std::uint32_t length) const {
        return {reinterpret_cast<const char *>(data + offsets[5] + offset), length};
    }
    WordView word(std::size_t index) const {
        const auto *entry = record(0, index, word_size);
        return {string(get32(entry), get32(entry + 4)), string(get32(entry + 8), get32(entry + 12)),
                string(get32(entry + 16), get32(entry + 20)),
                {data + offsets[5] + get32(entry + 24), get32(entry + 28)}, get32(entry + 32)};
    }
};

WordView Dictionary::word(std::size_t index) const {
    if (index >= size()) throw std::out_of_range("dictionary word index");
    if (mapping_) return mapping_->word(index);
    const auto &entry = words_[index];
    return {entry.text, entry.pronunciation, entry.letters, entry.boundaries, entry.frequency};
}

bool Dictionary::save_binary(const std::filesystem::path &path, std::string &error) const {
    try {
        if (mapping_) {
            if (mapping_->initial_root != 0) return atomic_write(path, {mapping_->data, mapping_->length}, error);
            // Reindex legacy v1 data offline, without requiring its original TSV.
            // Queries keep their small mapped working set; only compilation copies.
            Dictionary upgraded;
            upgraded.words_.reserve(size());
            for (std::size_t i = 0; i < size(); ++i) {
                const auto view = word(i);
                upgraded.words_.push_back({std::string(view.text), std::string(view.pronunciation),
                    std::string(view.letters), {view.boundaries.begin(), view.boundaries.end()}, view.frequency});
            }
            upgraded.word_count_ = size();
            upgraded.build_index();
            return upgraded.save_binary(path, error);
        }
        if (words_.empty() || nodes_.empty()) { error = "cannot write an empty dictionary"; return false; }
        std::array<Bytes, 6> sections;
        const auto append_string = [&](std::string_view value) {
            const auto offset = narrow(sections[5].size());
            sections[5].insert(sections[5].end(), value.begin(), value.end());
            return offset;
        };
        for (const auto &entry : words_) {
            for (const auto value : {std::string_view(entry.text), std::string_view(entry.pronunciation),
                                     std::string_view(entry.letters)}) {
                append32(sections[0], append_string(value));
                append32(sections[0], narrow(value.size()));
            }
            append32(sections[0], narrow(sections[5].size()));
            append32(sections[0], narrow(entry.boundaries.size()));
            append32(sections[0], entry.frequency);
            sections[5].insert(sections[5].end(), entry.boundaries.begin(), entry.boundaries.end());
        }
        // Collapse paths without terminal words, completions or branches.
        // Intermediate final-syllable completion nodes are deliberately kept.
        std::vector<std::size_t> kept;
        std::vector<std::uint32_t> remap(nodes_.size());
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (i <= 1 || nodes_[i].children.size() != 1 || !nodes_[i].words.empty() || !nodes_[i].completions.empty()) {
                remap[i] = narrow(kept.size());
                kept.push_back(i);
            }
        }
        for (const auto id : kept) {
            const auto &node = nodes_[id];
            for (const auto [offset, count] : {
                     std::pair{sections[2].size() / edge_size, node.children.size()},
                     std::pair{sections[3].size() / 4, node.words.size()},
                     std::pair{sections[4].size() / 4, node.completions.size()}}) {
                append32(sections[1], narrow(offset));
                append32(sections[1], narrow(count));
            }
            for (const auto &[letter, target] : node.children) {
                std::string label(1, letter);
                std::size_t destination = target;
                while (nodes_[destination].children.size() == 1 && nodes_[destination].words.empty() &&
                       nodes_[destination].completions.empty()) {
                    label += nodes_[destination].children[0].first;
                    destination = nodes_[destination].children[0].second;
                }
                append32(sections[2], append_string(label));
                append32(sections[2], narrow(label.size()));
                append32(sections[2], remap[destination]);
            }
            for (const auto index : node.words) append32(sections[3], narrow(index));
            for (const auto index : node.completions) append32(sections[4], narrow(index));
        }
        Bytes output(header_size);
        std::copy(magic.begin(), magic.end(), output.begin());
        put32(output, 8, 2);
        put32(output, 104, remap[1]);
        put32(output, 12, header_size);
        for (std::size_t i = 0; i < 5; ++i) {
            const std::array<std::size_t, 5> strides = {word_size, node_size, edge_size, 4, 4};
            put32(output, 24 + i * 4, narrow(sections[i].size() / strides[i]));
        }
        put64(output, 48, total_frequency_);
        for (std::size_t i = 0; i < sections.size(); ++i) {
            put64(output, 56 + i * 8, output.size());
            output.insert(output.end(), sections[i].begin(), sections[i].end());
        }
        put64(output, 16, output.size());
        put32(output, 44, crc32(std::span(output).subspan(header_size)));
        if (output.size() > max_file_size) { error = "dictionary exceeds 1 GiB"; return false; }
        return atomic_write(path, output, error);
    } catch (const std::exception &exception) { error = exception.what(); return false; }
}

DictionaryLoadResult Dictionary::load_binary(const std::filesystem::path &path) {
    DictionaryLoadResult result;
    const auto fail = [&](std::string message) { result.error = std::move(message); return result; };
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return fail(std::strerror(errno));
    struct stat info{};
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < static_cast<off_t>(header_size) ||
        static_cast<std::uint64_t>(info.st_size) > max_file_size) {
        close(fd);
        return fail("invalid dictionary file type or size");
    }
    auto mapping = std::make_shared<MappedDictionary>();
    mapping->length = static_cast<std::size_t>(info.st_size);
    void *address = mmap(nullptr, mapping->length, PROT_READ, MAP_PRIVATE, fd, 0);
    const int map_error = errno;
    close(fd);
    if (address == MAP_FAILED) return fail(std::strerror(map_error));
    mapping->data = static_cast<const std::uint8_t *>(address);
    const auto *data = mapping->data;
    if (!std::equal(magic.begin(), magic.end(), data) || (get32(data + 8) != 1 && get32(data + 8) != 2) ||
        get32(data + 12) != header_size || get64(data + 16) != mapping->length) return fail("unsupported dictionary header");
    for (std::size_t i = 0; i < mapping->counts.size(); ++i) mapping->counts[i] = get32(data + 24 + i * 4);
    if (mapping->counts[0] == 0 || mapping->counts[0] > 2000000 || mapping->counts[1] == 0) return fail("invalid dictionary counts");
    if (get32(data + 8) == 2) {
        mapping->initial_root = get32(data + 104);
        if (mapping->initial_root == 0 || mapping->initial_root >= mapping->counts[1]) return fail("invalid initial index root");
    }
    std::uint64_t expected = header_size;
    const std::array<std::size_t, 5> strides = {word_size, node_size, edge_size, 4, 4};
    for (std::size_t i = 0; i < mapping->offsets.size(); ++i) {
        mapping->offsets[i] = get64(data + 56 + i * 8);
        if (mapping->offsets[i] != expected || expected > mapping->length) return fail("invalid dictionary section bounds");
        if (i < strides.size()) expected += static_cast<std::uint64_t>(mapping->counts[i]) * strides[i];
    }
    if (crc32({data + header_size, mapping->length - header_size}) != get32(data + 44)) return fail("dictionary checksum mismatch");
    const auto blob_size = mapping->length - mapping->offsets[5];
    std::uint64_t frequency = 0;
    detail::SyllableInventory inventory;
    for (std::size_t i = 0; i < mapping->counts[0]; ++i) {
        const auto *entry = mapping->record(0, i, word_size);
        for (std::size_t field = 0; field < 4; ++field) {
            const std::uint64_t offset = get32(entry + field * 8), length = get32(entry + field * 8 + 4);
            if (length == 0 || length > 256 || offset > blob_size || length > blob_size - offset) return fail("invalid word bounds");
        }
        const auto word = mapping->word(i);
        if (!valid_dictionary_text(word.text)) return fail("invalid dictionary UTF-8 text");
        if (word.letters.size() > max_input_bytes || word.boundaries.back() != word.letters.size()) return fail("invalid syllable boundaries");
        std::uint8_t previous = 0;
        for (const auto boundary : word.boundaries) {
            if (boundary <= previous || boundary > word.letters.size()) return fail("invalid syllable boundaries");
            previous = boundary;
        }
        if (!std::all_of(word.letters.begin(), word.letters.end(), [](char letter) { return letter >= 'a' && letter <= 'z'; })) {
            return fail("invalid dictionary letters");
        }
        frequency += word.frequency;
        inventory.add(word);
    }
    if (frequency != get64(data + 48)) return fail("invalid total dictionary frequency");
    for (std::size_t i = 0; i < mapping->counts[1]; ++i) {
        const auto *node = mapping->record(1, i, node_size);
        for (std::size_t group = 0; group < 3; ++group) {
            const std::uint64_t begin = get32(node + group * 8), count = get32(node + group * 8 + 4);
            if (begin > mapping->counts[group + 2] || count > mapping->counts[group + 2] - begin) return fail("invalid node bounds");
        }
        if (get32(node + 4) > 26) return fail("too many child edges");
        std::uint32_t letters = 0;
        for (std::size_t edge = 0; edge < get32(node + 4); ++edge) {
            const auto *entry = mapping->record(2, get32(node) + edge, edge_size);
            const std::uint64_t offset = get32(entry), length = get32(entry + 4);
            const auto target = get32(entry + 8);
            if (length == 0 || length > max_input_bytes || offset > blob_size || length > blob_size - offset) return fail("invalid edge label bounds");
            const auto label = mapping->string(static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(length));
            if (!std::all_of(label.begin(), label.end(), [](char c) { return c >= 'a' && c <= 'z'; })) return fail("invalid edge letters");
            const auto letter = label.front();
            if (target <= i || target >= mapping->counts[1] || (letters & (1u << (letter - 'a')))) {
                return fail("invalid child edge");
            }
            letters |= 1u << (letter - 'a');
        }
    }
    for (std::size_t section : {3, 4}) {
        for (std::size_t i = 0; i < mapping->counts[section]; ++i) {
            if (get32(mapping->record(section, i, 4)) >= mapping->counts[0]) return fail("invalid word reference");
        }
    }
    Dictionary next;
    next.word_count_ = mapping->counts[0];
    next.total_frequency_ = frequency;
    next.mapping_ = std::move(mapping);
    next.syllables_ = inventory.finish();
    result.ok = true;
    result.entries = next.size();
    // Validation scans the whole file. Release those clean pages from this
    // process; subsequent queries fault in only the index paths they use.
    madvise(const_cast<std::uint8_t *>(next.mapping_->data), next.mapping_->length, MADV_DONTNEED);
    *this = std::move(next);
    return result;
}

std::vector<DictionaryMatch> Dictionary::mapped_matches(const PinyinInput &input, std::size_t start) const {
    std::vector<DictionaryMatch> result;
    if (start >= input.letters.size()) return result;
    const auto &map = *mapping_;
    detail::append_spelling_aliases(input, start, result,
        [&](std::size_t node, const auto &visit) {
            const auto *parent = map.record(1, node, node_size);
            for (std::size_t i = 0; i < get32(parent + 4); ++i) {
                const auto *edge = map.record(2, get32(parent) + i, edge_size);
                visit(map.string(get32(edge), get32(edge + 4)), get32(edge + 8));
            }
        }, [&](std::size_t node, bool completion, const auto &visit) {
            const auto *entry = map.record(1, node, node_size);
            const std::size_t group = completion ? 2 : 1;
            for (std::size_t i = 0; i < get32(entry + group * 8 + 4); ++i)
                if (!visit(get32(map.record(group + 2, get32(entry + group * 8) + i, 4)))) break;
        }, [&](std::size_t index, std::size_t end) {
            return matches_boundaries(word(index), input, start, end) && detail::valid_spelling_alias(word(index), input, start, end);
        });
    if (map.initial_root != 0) {
        detail::append_abbreviations(input, start, map.initial_root, result, syllables_,
            [&](std::size_t node, const auto &visit) {
                const auto *parent = map.record(1, node, node_size);
                for (std::size_t i = 0; i < get32(parent + 4); ++i) {
                    const auto *edge = map.record(2, get32(parent) + i, edge_size);
                    visit(map.string(get32(edge), get32(edge + 4)), get32(edge + 8));
                }
            },
            [&](std::size_t node, const auto &visit) {
                const auto *entry = map.record(1, node, node_size);
                for (std::size_t i = 0; i < get32(entry + 12); ++i)
                    if (!visit(get32(map.record(3, get32(entry + 8) + i, 4)))) break;
            }, [&](std::size_t index) { return word(index); });
    }
    std::size_t node = 0;
    for (std::size_t pos = start; pos < input.letters.size();) {
        const auto *parent = map.record(1, node, node_size);
        std::optional<std::size_t> target;
        std::size_t advance = 0;
        for (std::size_t i = 0; i < get32(parent + 4); ++i) {
            const auto *edge = map.record(2, get32(parent) + i, edge_size);
            const auto label = map.string(get32(edge), get32(edge + 4));
            if (std::string_view(input.letters).substr(pos).starts_with(label)) {
                target = get32(edge + 8); advance = label.size(); break;
            }
        }
        if (!target) break;
        node = *target; pos += advance;
        const auto *entry = map.record(1, node, node_size);
        for (std::size_t group : {1, 2}) {
            if (group == 2 && pos != input.letters.size()) continue;
            std::size_t accepted = 0;
            for (std::size_t i = 0; i < get32(entry + group * 8 + 4); ++i) {
                const auto index = get32(map.record(group + 2, get32(entry + group * 8) + i, 4));
                if (matches_boundaries(word(index), input, start, pos)) {
                    result.push_back({index, pos, group == 2});
                    if (group == 2 && ++accepted == 128) break;
                }
            }
        }
    }
    return result;
}

std::vector<std::size_t> Dictionary::mapped_exact_words(std::string_view letters, std::size_t limit) const {
    const auto &map = *mapping_;
    std::size_t node = 0;
    for (std::size_t pos = 0; pos < letters.size();) {
        const auto *parent = map.record(1, node, node_size);
        std::optional<std::size_t> target;
        std::size_t advance = 0;
        const auto remaining = letters.substr(pos);
        for (std::size_t i = 0; i < get32(parent + 4); ++i) {
            const auto *edge = map.record(2, get32(parent) + i, edge_size);
            const auto label = map.string(get32(edge), get32(edge + 4));
            if (remaining.starts_with(label)) {
                target = get32(edge + 8);
                advance = label.size();
                break;
            }
        }
        if (!target) return {};
        node = *target;
        pos += advance;
    }
    const auto *entry = map.record(1, node, node_size);
    const auto total = static_cast<std::size_t>(get32(entry + 12));
    const auto count = std::min(limit, total);
    std::vector<std::size_t> result;
    result.reserve(count);
    const auto offset = get32(entry + 8);
    for (std::size_t i = 0; i < count; ++i) result.push_back(get32(map.record(3, offset + i, 4)));
    return result;
}

std::vector<std::size_t> Dictionary::mapped_prefix_completions(const PinyinInput &input, std::size_t limit) const {
    const auto &map = *mapping_;
    std::size_t node = 0;
    for (std::size_t pos = 0; pos < input.letters.size();) {
        const auto *parent = map.record(1, node, node_size);
        std::optional<std::size_t> target;
        std::size_t advance = 0;
        bool ended_mid_edge = false;
        const std::string_view remaining(input.letters.data() + pos, input.letters.size() - pos);
        for (std::size_t i = 0; i < get32(parent + 4); ++i) {
            const auto *edge = map.record(2, get32(parent) + i, edge_size);
            const auto label = map.string(get32(edge), get32(edge + 4));
            if (remaining.starts_with(label)) {
                target = get32(edge + 8);
                advance = label.size();
                break;
            }
            if (label.starts_with(remaining)) {
                target = get32(edge + 8);
                advance = remaining.size();
                ended_mid_edge = true;
                break;
            }
        }
        if (!target) return {};
        node = *target;
        pos += advance;
        if (ended_mid_edge) break;
    }

    std::deque<std::size_t> queue;
    queue.push_back(node);
    std::vector<std::size_t> collected;
    std::unordered_set<std::size_t> seen;
    std::size_t visited = 0;
    while (!queue.empty() && visited < 96 && collected.size() < 48) {
        const std::size_t cur = queue.front();
        queue.pop_front();
        ++visited;
        const auto *entry = map.record(1, cur, node_size);
        const std::size_t word_off = get32(entry + 8);
        const std::size_t word_cnt = get32(entry + 12);
        for (std::size_t i = 0; i < word_cnt; ++i) {
            const std::size_t idx = get32(map.record(3, word_off + i, 4));
            const auto w = word(idx);
            if (w.letters.size() > input.letters.size() &&
                matches_boundaries(w, input, 0, input.letters.size()) &&
                seen.insert(idx).second) {
                collected.push_back(idx);
                if (collected.size() >= 48) break;
            }
        }
        if (collected.size() >= 48) break;
        const std::size_t edge_off = get32(entry);
        const std::size_t edge_cnt = get32(entry + 4);
        for (std::size_t i = 0; i < edge_cnt; ++i) {
            const auto *edge = map.record(2, edge_off + i, edge_size);
            if (visited + queue.size() < 96) queue.push_back(get32(edge + 8));
        }
    }

    std::sort(collected.begin(), collected.end(), [&](std::size_t a, std::size_t b) {
        const auto wa = word(a), wb = word(b);
        if (wa.frequency != wb.frequency) return wa.frequency > wb.frequency;
        if (wa.letters.size() != wb.letters.size()) return wa.letters.size() < wb.letters.size();
        return wa.text < wb.text;
    });
    if (collected.size() > limit) collected.resize(limit);
    return collected;
}

}  // namespace spinel::ime
