#include "dictionary.hpp"
#include "abbreviation_matcher.hpp"

#include <algorithm>
#include <charconv>
#include <deque>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace spinel::ime {
namespace {

std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

char ascii_lower(char letter) {
    return letter >= 'A' && letter <= 'Z' ? static_cast<char>(letter + ('a' - 'A')) : letter;
}

bool valid_utf8_word(std::string_view text) {
    if (text.empty() || text.size() > 256) return false;
    for (std::size_t pos = 0; pos < text.size();) {
        const auto lead = static_cast<unsigned char>(text[pos]);
        if (lead < 0x20 || lead == 0x7f) return false;
        if (lead < 0x80) {
            ++pos;
            continue;
        }
        std::size_t length = 0;
        std::uint32_t codepoint = 0;
        std::uint32_t minimum = 0;
        if (lead >= 0xc2 && lead <= 0xdf) {
            length = 2;
            codepoint = lead & 0x1f;
            minimum = 0x80;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            length = 3;
            codepoint = lead & 0x0f;
            minimum = 0x800;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            length = 4;
            codepoint = lead & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (length > text.size() - pos) return false;
        for (std::size_t offset = 1; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(text[pos + offset]);
            if ((next & 0xc0) != 0x80) return false;
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if (codepoint < minimum || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff) ||
            (codepoint >= 0x80 && codepoint <= 0x9f)) return false;
        pos += length;
    }
    return true;
}

bool valid_syllable(const std::string &syllable) {
    static const std::unordered_set<std::string> syllables = [] {
        std::istringstream input(
            "a ai an ang ao ba bai ban bang bao bei ben beng bi bian biang biao bie bin bing bo bu "
            "ca cai can cang cao ce cei cen ceng cha chai chan chang chao che chen cheng chi chong chou "
            "chu chua chuai chuan chuang chui chun chuo ci cong cou cu cuan cui cun cuo "
            "da dai dan dang dao de dei den deng di dia dian diao die ding diu dong dou du duan dui dun duo "
            "e ei en eng er fa fan fang fei fen feng fiao fo fou fu "
            "ga gai gan gang gao ge gei gen geng gong gou gu gua guai guan guang gui gun guo "
            "ha hai han hang hao he hei hen heng hm hng hong hou hu hua huai huan huang hui hun huo "
            "ji jia jian jiang jiao jie jin jing jiong jiu ju juan jue jun "
            "ka kai kan kang kao ke kei ken keng kong kou ku kua kuai kuan kuang kui kun kuo "
            "la lai lan lang lao le lei leng li lia lian liang liao lie lin ling liu lo long lou lu luan lun luo lv lve lue "
            "m ma mai man mang mao me mei men meng mi mian miao mie min ming miu mo mou mu "
            "n na nai nan nang nao ne nei nen neng ng ni nia nian niang niao nie nin ning niu nong nou nu nuan nun nuo nv nve nue "
            "o ou pa pai pan pang pao pei pen peng pi pian piao pie pin ping po pou pu "
            "qi qia qian qiang qiao qie qin qing qiong qiu qu quan que qun "
            "ran rang rao re ren reng ri rong rou ru rua ruan rui run ruo "
            "sa sai san sang sao se sen seng sha shai shan shang shao she shei shen sheng shi shou "
            "shu shua shuai shuan shuang shui shun shuo si song sou su suan sui sun suo "
            "ta tai tan tang tao te tei teng ti tian tiao tie ting tong tou tu tuan tui tun tuo "
            "wa wai wan wang wei wen weng wo wu "
            "xi xia xian xiang xiao xie xin xing xiong xiu xu xuan xue xun "
            "ya yan yang yao ye yi yin ying yo yong you yu yuan yue yun "
            "za zai zan zang zao ze zei zen zeng zha zhai zhan zhang zhao zhe zhei zhen zheng zhi "
            "zhong zhou zhu zhua zhuai zhuan zhuang zhui zhun zhuo zi zong zou zu zuan zui zun zuo");
        std::unordered_set<std::string> result;
        for (std::string value; input >> value;) result.insert(std::move(value));
        return result;
    }();
    return syllables.contains(syllable);
}

bool parse_pronunciation(std::string_view raw, Word &word) {
    std::string normalized;
    for (std::size_t pos = 0; pos < raw.size(); ++pos) {
        const auto byte = static_cast<unsigned char>(raw[pos]);
        if (byte == 0xc3 && pos + 1 < raw.size() &&
            (static_cast<unsigned char>(raw[pos + 1]) == 0xbc ||
             static_cast<unsigned char>(raw[pos + 1]) == 0x9c)) {
            normalized += 'v';
            ++pos;
        } else {
            normalized += ascii_lower(raw[pos]);
        }
    }
    std::size_t start = 0;
    while (start < normalized.size()) {
        const auto end = normalized.find_first_of(" '\t", start);
        std::string syllable(normalized.substr(start, end - start));
        if (!syllable.empty() && syllable.back() >= '1' && syllable.back() <= '5') syllable.pop_back();
        if (!valid_syllable(syllable)) return false;
        if (!word.pronunciation.empty()) word.pronunciation += ' ';
        word.pronunciation += syllable;
        word.letters += syllable;
        if (word.letters.size() > max_input_bytes) return false;
        word.boundaries.push_back(static_cast<std::uint8_t>(word.letters.size()));
        if (end == std::string::npos) break;
        start = normalized.find_first_not_of(" '\t", end);
        if (start == std::string::npos) break;
    }
    return !word.letters.empty() && word.letters.size() <= max_input_bytes;
}

}  // namespace

bool valid_dictionary_text(std::string_view text) { return valid_utf8_word(text); }

bool valid_pinyin_syllable(std::string_view syllable) {
    return syllable.size() <= 6 && valid_syllable(std::string(syllable));
}

std::optional<PinyinInput> parse_pinyin_input(std::string_view raw) {
    if (raw.empty() || raw.size() > max_input_bytes) return std::nullopt;
    PinyinInput result;
    bool separator = true;
    for (char value : raw) {
        const char letter = ascii_lower(value);
        if (letter >= 'a' && letter <= 'z') {
            result.letters += letter;
            separator = false;
        } else if ((letter == '\'' || letter == ' ') && !separator) {
            result.boundaries.push_back(result.letters.size());
            separator = true;
        } else {
            return std::nullopt;
        }
    }
    return result;
}

DictionaryLoadResult Dictionary::load(std::istream &input) {
    std::istream *streams[] = {&input};
    return load(streams);
}

bool Dictionary::append_streams(std::span<std::istream *const> inputs,
                                std::unordered_map<std::string, std::size_t> &duplicates,
                                DictionaryLoadResult &result) {
    bool metadata = false;
    bool saw_data = false;
    std::size_t line_number = 0;
    const auto fail = [&](const std::string &message) {
        result.error_line = line_number;
        result.error = message;
        return false;
    };
    std::string line;
    for (std::size_t source = 0; source < inputs.size(); ++source) {
        result.error_source = source;
        if (!inputs[source]) return fail("missing dictionary input stream");
        auto &input = *inputs[source];
        metadata = false;
        saw_data = false;
        line_number = 0;
        for (;;) {
            line.clear();
            char value = 0;
            while (input.get(value)) {
                if (value == '\n') break;
                if (line.size() == 16384) {
                    ++line_number;
                    return fail("dictionary line exceeds 16384 bytes");
                }
                line += value;
            }
            if (!input && line.empty()) break;
            ++line_number;
            std::string_view text(line);
            if (line_number == 1 && text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
            text = trim(text);
            if (text.empty() || text.front() == '#') continue;
            if (!saw_data && text == "---" && !metadata) {
                metadata = true;
                continue;
            }
            if (metadata) {
                if (text == "...") metadata = false;
                continue;
            }
            saw_data = true;
            const auto first_tab = text.find('\t');
            if (first_tab == std::string_view::npos) return fail("expected word, pinyin and optional frequency separated by tabs");
            const auto second_tab = text.find('\t', first_tab + 1);
            if (second_tab != std::string_view::npos && text.find('\t', second_tab + 1) != std::string_view::npos) {
                return fail("dictionary row has more than three columns");
            }
            Word word;
            word.text = trim(text.substr(0, first_tab));
            if (!valid_utf8_word(word.text)) return fail("word is empty, too long or contains invalid UTF-8/control characters");
            const auto pronunciation = trim(text.substr(first_tab + 1, second_tab - first_tab - 1));
            if (!parse_pronunciation(pronunciation, word)) return fail("invalid or unsupported pinyin syllable");
            if (second_tab != std::string_view::npos) {
                const auto weight = trim(text.substr(second_tab + 1));
                if (!weight.empty()) {
                    const auto parsed = std::from_chars(weight.data(), weight.data() + weight.size(), word.frequency);
                    if (parsed.ec != std::errc{} || parsed.ptr != weight.data() + weight.size()) {
                        return fail("frequency must be an unsigned 32-bit integer");
                    }
                }
            }
            const std::string key = word.text + '\t' + word.pronunciation;
            const auto existing = duplicates.find(key);
            if (existing != duplicates.end()) {
                auto &frequency = words_[existing->second].frequency;
                const auto sum = static_cast<std::uint64_t>(frequency) + word.frequency;
                frequency = static_cast<std::uint32_t>(std::min(sum, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())));
                ++result.duplicates;
            } else {
                if (words_.size() >= 2000000) return fail("dictionary exceeds two million entries");
                duplicates.emplace(key, words_.size());
                words_.push_back(std::move(word));
            }
        }
        if (input.bad()) return fail("failed to read dictionary");
        if (metadata) return fail("unterminated dictionary metadata header");
    }
    return true;
}

DictionaryLoadResult Dictionary::load(std::span<std::istream *const> inputs) {
    Dictionary next;
    DictionaryLoadResult result;
    std::unordered_map<std::string, std::size_t> duplicates;
    if (!next.append_streams(inputs, duplicates, result)) return result;
    if (next.words_.empty()) {
        result.error = "dictionary contains no entries";
        return result;
    }
    // The duplicate table is only needed during import. Reuse its allocations
    // while building the larger query index instead of retaining both tables.
    duplicates.clear();
    duplicates.rehash(0);
    next.build_index();
    next.word_count_ = next.words_.size();
    result.entries = next.words_.size();
    result.ok = true;
    *this = std::move(next);
    return result;
}

DictionaryLoadResult Dictionary::load_with_base(const std::filesystem::path &base_binary,
                                                std::span<std::istream *const> extra_inputs) {
    Dictionary base;
    DictionaryLoadResult result = base.load_binary(base_binary);
    if (!result.ok) return result;

    Dictionary next;
    std::unordered_map<std::string, std::size_t> duplicates;
    const auto base_count = base.size();
    next.words_.reserve(base_count);
    duplicates.reserve(base_count);
    for (std::size_t i = 0; i < base_count; ++i) {
        const auto view = base.word(i);
        Word w{std::string(view.text), std::string(view.pronunciation),
               std::string(view.letters), {view.boundaries.begin(), view.boundaries.end()},
               view.frequency};
        std::string key = w.text + '\t' + w.pronunciation;
        auto it = duplicates.find(key);
        if (it != duplicates.end()) {
            auto &frequency = next.words_[it->second].frequency;
            const auto sum = static_cast<std::uint64_t>(frequency) + w.frequency;
            frequency = static_cast<std::uint32_t>(std::min(sum, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())));
            ++result.duplicates;
        } else {
            duplicates.emplace(std::move(key), next.words_.size());
            next.words_.push_back(std::move(w));
        }
    }
    result.error_line = 0;
    result.error_source = 0;
    if (!next.append_streams(extra_inputs, duplicates, result)) return result;
    if (next.words_.empty()) {
        result.error = "dictionary contains no entries";
        return result;
    }
    duplicates.clear();
    duplicates.rehash(0);
    next.build_index();
    next.word_count_ = next.words_.size();
    result.entries = next.words_.size();
    result.ok = true;
    *this = std::move(next);
    return result;
}

std::optional<std::size_t> Dictionary::child(std::size_t node, char letter) const {
    for (const auto &[key, index] : nodes_[node].children) {
        if (key == letter) return index;
    }
    return std::nullopt;
}

void Dictionary::build_index() {
    detail::SyllableInventory inventory;
    nodes_.resize(2); // Full spelling root 0, multi-syllable initials root 1.
    for (std::size_t index = 0; index < words_.size(); ++index) {
        const auto &word = words_[index];
        inventory.add({word.text, word.pronunciation, word.letters, word.boundaries, word.frequency});
        total_frequency_ += word.frequency;
        const std::size_t last_syllable_start = word.boundaries.size() > 1 ? word.boundaries[word.boundaries.size() - 2] : 0;
        std::size_t node = 0;
        for (std::size_t offset = 0; offset < word.letters.size(); ++offset) {
            auto next = child(node, word.letters[offset]);
            if (!next) {
                next = nodes_.size();
                nodes_[node].children.emplace_back(word.letters[offset], *next);
                nodes_.emplace_back();
            }
            node = *next;
            if (offset + 1 > last_syllable_start && offset + 1 < word.letters.size()) {
                nodes_[node].completions.push_back(index);
            }
        }
        nodes_[node].words.push_back(index);
        if (word.boundaries.size() < 2) continue;
        node = 1;
        std::size_t begin = 0;
        for (const auto end : word.boundaries) {
            const char initial = word.letters[begin];
            auto next = child(node, initial);
            if (!next) {
                next = nodes_.size();
                nodes_[node].children.emplace_back(initial, *next);
                nodes_.emplace_back();
            }
            node = *next;
            begin = end;
        }
        nodes_[node].words.push_back(index);
    }
    for (auto &node : nodes_) {
        const auto better_word = [&](std::size_t lhs, std::size_t rhs) {
            if (words_[lhs].frequency != words_[rhs].frequency) return words_[lhs].frequency > words_[rhs].frequency;
            if (words_[lhs].text != words_[rhs].text) return words_[lhs].text < words_[rhs].text;
            return words_[lhs].pronunciation < words_[rhs].pronunciation;
        };
        std::sort(node.words.begin(), node.words.end(), better_word);
        std::sort(node.completions.begin(), node.completions.end(), better_word);
    }
    syllables_ = inventory.finish();
}

bool Dictionary::matches_boundaries(WordView word, const PinyinInput &input,
                                     std::size_t start, std::size_t end) const {
    for (const auto boundary : input.boundaries) {
        if (boundary > start && boundary <= end &&
            !std::binary_search(word.boundaries.begin(), word.boundaries.end(), boundary - start)) return false;
    }
    return true;
}

// Shared syllable matching supports initials, zh/ch/sh and mixed full spelling.
void Dictionary::append_initial_matches(const PinyinInput &input, std::size_t start,
                                        std::vector<DictionaryMatch> &result) const {
    if (nodes_.size() < 2) return;
    detail::append_abbreviations(input, start, 1, result, syllables_,
        [&](std::size_t node, const auto &visit) {
            for (const auto &[letter, target] : nodes_[node].children) visit(std::string_view(&letter, 1), target);
        },
        [&](std::size_t node, const auto &visit) {
            for (const auto index : nodes_[node].words) if (!visit(index)) break;
        }, [&](std::size_t index) { return word(index); });
}

std::vector<DictionaryMatch> Dictionary::matches(const PinyinInput &input, std::size_t start) const {
    if (input.letters.size() > max_input_bytes || start >= input.letters.size()) return {};
    if (mapping_) return mapped_matches(input, start);
    std::vector<DictionaryMatch> result;
    if (nodes_.empty() || start >= input.letters.size()) return result;
    append_initial_matches(input, start, result);
    detail::append_spelling_aliases(input, start, result,
        [&](std::size_t node, const auto &visit) {
            for (const auto &[letter, target] : nodes_[node].children) visit(std::string_view(&letter, 1), target);
        }, [&](std::size_t node, bool completion, const auto &visit) {
            for (const auto index : completion ? nodes_[node].completions : nodes_[node].words) if (!visit(index)) break;
        }, [&](std::size_t index, std::size_t end) {
            return matches_boundaries(word(index), input, start, end) && detail::valid_spelling_alias(word(index), input, start, end);
        });
    std::size_t node = 0;
    for (std::size_t pos = start; pos < input.letters.size(); ++pos) {
        const auto next = child(node, input.letters[pos]);
        if (!next) return result;
        node = *next;
        for (const auto index : nodes_[node].words) {
            if (matches_boundaries(word(index), input, start, pos + 1)) result.push_back({index, pos + 1, false});
        }
        if (pos + 1 == input.letters.size()) {
            std::size_t completions = 0;
            for (const auto index : nodes_[node].completions) {
                if (matches_boundaries(word(index), input, start, pos + 1)) {
                    result.push_back({index, pos + 1, true});
                    if (++completions == 128) break;
                }
            }
        }
    }
    return result;
}

std::vector<std::size_t> Dictionary::exact_words(std::string_view letters, std::size_t limit) const {
    if (letters.empty() || letters.size() > max_input_bytes || limit == 0) return {};
    if (mapping_) return mapped_exact_words(letters, limit);
    if (nodes_.empty()) return {};
    std::size_t node = 0;
    for (const char letter : letters) {
        const auto next = child(node, letter);
        if (!next) return {};
        node = *next;
    }
    const auto &indices = nodes_[node].words;
    const auto count = std::min(limit, indices.size());
    return {indices.begin(), indices.begin() + static_cast<std::ptrdiff_t>(count)};
}

std::vector<std::size_t> Dictionary::prefix_completions(const PinyinInput &input, std::size_t limit) const {
    if (input.letters.size() < 4 || limit == 0) return {};
    if (mapping_) return mapped_prefix_completions(input, limit);
    if (nodes_.empty()) return {};

    std::size_t node = 0;
    for (const char letter : input.letters) {
        const auto next = child(node, letter);
        if (!next) return {};
        node = *next;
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
        for (const auto idx : nodes_[cur].words) {
            const auto w = word(idx);
            if (w.letters.size() > input.letters.size() &&
                matches_boundaries(w, input, 0, input.letters.size()) &&
                seen.insert(idx).second) {
                collected.push_back(idx);
                if (collected.size() >= 48) break;
            }
        }
        if (collected.size() >= 48) break;
        for (const auto &[ch, target] : nodes_[cur].children) {
            (void)ch;
            if (visited + queue.size() < 96) queue.push_back(target);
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
