#include "lexicon_import.hpp"
#include "dictionary.hpp"
#include "storage.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <unordered_map>
#include <vector>

namespace spinel::ime {
namespace {

constexpr std::size_t max_source_bytes = 32 * 1024 * 1024;
constexpr std::size_t max_pack_entries = 500000;

std::string_view trim_sv(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

char ascii_lower_ch(char ch) {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

std::string to_lower_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) out.push_back(ascii_lower_ch(ch));
    return out;
}

std::uint16_t read_le16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}

void append_utf8(std::string &out, std::uint32_t cp) {
    if (cp <= 0x7f) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7ff) {
        out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0x10ffff) {
        out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

std::string decode_utf16le(const std::uint8_t *data, std::size_t bytes, bool stop_at_nul = true) {
    std::string out;
    out.reserve(bytes);
    for (std::size_t i = 0; i + 1 < bytes; i += 2) {
        std::uint32_t unit = read_le16(data + i);
        if (stop_at_nul && unit == 0) break;
        if (unit >= 0xd800 && unit <= 0xdbff) {
            if (i + 3 < bytes) {
                const std::uint32_t low = read_le16(data + i + 2);
                if (low >= 0xdc00 && low <= 0xdfff) {
                    const std::uint32_t cp = 0x10000 + (((unit - 0xd800) << 10) | (low - 0xdc00));
                    append_utf8(out, cp);
                    i += 2;
                    continue;
                }
            }
            continue;
        }
        if (unit >= 0xdc00 && unit <= 0xdfff) continue;
        append_utf8(out, unit);
    }
    return out;
}

bool normalize_pinyin_phrase(std::string_view raw, std::string &out) {
    std::string normalized;
    normalized.reserve(raw.size());
    for (std::size_t pos = 0; pos < raw.size(); ++pos) {
        const auto byte = static_cast<unsigned char>(raw[pos]);
        if (byte == 0xc3 && pos + 1 < raw.size() &&
            (static_cast<unsigned char>(raw[pos + 1]) == 0xbc ||
             static_cast<unsigned char>(raw[pos + 1]) == 0x9c)) {
            normalized.push_back('v');
            ++pos;
        } else {
            normalized.push_back(ascii_lower_ch(raw[pos]));
        }
    }
    out.clear();
    std::size_t letters = 0;
    std::size_t start = 0;
    while (start < normalized.size()) {
        const auto end = normalized.find_first_of(" '\t", start);
        std::string syllable(normalized.substr(start, end - start));
        if (!syllable.empty() && syllable.back() >= '1' && syllable.back() <= '5') {
            syllable.pop_back();
        }
        if (!valid_pinyin_syllable(syllable)) return false;
        if (letters + syllable.size() > max_input_bytes) return false;
        if (!out.empty()) out.push_back(' ');
        out.append(syllable);
        letters += syllable.size();
        if (end == std::string::npos) break;
        start = normalized.find_first_not_of(" '\t", end);
        if (start == std::string::npos) break;
    }
    return !out.empty();
}

void sanitize_title(std::string &title, const std::filesystem::path &source) {
    std::string cleaned;
    cleaned.reserve(title.size());
    for (char ch : title) {
        if (ch == '\t' || ch == '\r' || ch == '\n') cleaned.push_back(' ');
        else cleaned.push_back(ch);
    }
    cleaned = std::string(trim_sv(cleaned));
    if (cleaned.empty() || !valid_dictionary_text(cleaned)) {
        cleaned = source.stem().string();
        if (cleaned.ends_with(".dict")) cleaned.resize(cleaned.size() - 5);
    }
    title = std::move(cleaned);
}

struct PackCollector {
    std::unordered_map<std::string, std::size_t> index;
    struct Row {
        std::string word;
        std::string pinyin;
        std::uint32_t freq;
    };
    std::vector<Row> rows;
    std::size_t skipped = 0;

    bool add(std::string_view word_raw, std::string_view py_raw, std::uint32_t freq) {
        const std::string_view w = trim_sv(word_raw);
        if (!valid_dictionary_text(w)) {
            ++skipped;
            return false;
        }
        std::string py;
        if (!normalize_pinyin_phrase(py_raw, py)) {
            ++skipped;
            return false;
        }
        if (freq == 0) freq = 1;
        std::string key;
        key.reserve(w.size() + 1 + py.size());
        key.append(w);
        key.push_back('\t');
        key.append(py);
        auto it = index.find(key);
        if (it != index.end()) {
            auto &existing = rows[it->second].freq;
            const auto sum = static_cast<std::uint64_t>(existing) + freq;
            existing = static_cast<std::uint32_t>(std::min<std::uint64_t>(sum, std::numeric_limits<std::uint32_t>::max()));
            return true;
        }
        if (rows.size() >= max_pack_entries) {
            ++skipped;
            return false;
        }
        index.emplace(std::move(key), rows.size());
        rows.push_back({std::string(w), std::move(py), freq});
        return true;
    }

    std::string serialize() const {
        std::string out;
        out.reserve(rows.size() * 24);
        for (const auto &r : rows) {
            out.append(r.word);
            out.push_back('\t');
            out.append(r.pinyin);
            out.push_back('\t');
            out.append(std::to_string(r.freq));
            out.push_back('\n');
        }
        return out;
    }
};

bool is_scel_header(const std::vector<std::uint8_t> &buf) {
    if (buf.size() < 8) return false;
    return buf[0] == 0x40 && buf[1] == 0x15 && buf[2] == 0x00 && buf[3] == 0x00 &&
           (buf[4] == 0x44 || buf[4] == 0x45) && buf[5] == 0x43 && buf[6] == 0x53 && buf[7] == 0x01;
}

LexiconImportResult parse_scel(const std::vector<std::uint8_t> &buf,
                               const std::filesystem::path &source,
                               PackCollector &collector) {
    LexiconImportResult res;
    res.format = "scel";
    if (!is_scel_header(buf)) {
        res.error = "无效的搜狗细胞词库 (.scel) 文件头";
        return res;
    }
    const std::size_t primary_word_start = (buf[4] == 0x45) ? 0x26c4 : 0x2628;
    if (buf.size() <= 0x2628) {
        res.error = "无效的搜狗细胞词库 (.scel) 文件头";
        return res;
    }
    if (buf.size() >= 0x330) {
        res.title = decode_utf16le(buf.data() + 0x130, 0x200, true);
    }
    sanitize_title(res.title, source);

    constexpr std::size_t py_start = 0x1540;
    const std::size_t py_limit = std::min<std::size_t>(primary_word_start, buf.size());
    if (py_start + 4 > buf.size() ||
        buf[py_start] != 0x9d || buf[py_start + 1] != 0x01 ||
        buf[py_start + 2] != 0x00 || buf[py_start + 3] != 0x00) {
        res.error = "搜狗细胞词库拼音表标识无效";
        return res;
    }

    std::unordered_map<std::uint16_t, std::string> py_table;
    std::size_t pos = py_start + 4;
    while (pos + 4 <= py_limit) {
        const std::uint16_t idx = read_le16(buf.data() + pos);
        const std::uint16_t len = read_le16(buf.data() + pos + 2);
        pos += 4;
        if (len == 0 || pos + len > py_limit) break;
        std::string syl = to_lower_ascii(decode_utf16le(buf.data() + pos, len, true));
        pos += len;
        // Replace UTF-8 ü with v if present
        std::string norm;
        for (std::size_t i = 0; i < syl.size(); ++i) {
            if (static_cast<unsigned char>(syl[i]) == 0xc3 && i + 1 < syl.size() &&
                static_cast<unsigned char>(syl[i + 1]) == 0xbc) {
                norm.push_back('v');
                ++i;
            } else {
                norm.push_back(syl[i]);
            }
        }
        py_table[idx] = std::move(norm);
    }
    if (py_table.empty()) {
        res.error = "搜狗细胞词库拼音表为空";
        return res;
    }

    const std::size_t word_start = (primary_word_start < buf.size()) ? primary_word_start : 0x2628;
    pos = word_start;
    while (pos + 4 <= buf.size()) {
        const std::uint16_t same_count = read_le16(buf.data() + pos);
        const std::uint16_t py_bytes = read_le16(buf.data() + pos + 2);
        pos += 4;
        if (same_count == 0 || py_bytes == 0 || (py_bytes & 1u) != 0 || pos + py_bytes > buf.size()) {
            break;
        }
        std::string py_phrase;
        bool py_ok = true;
        for (std::size_t j = 0; j < py_bytes; j += 2) {
            const std::uint16_t idx = read_le16(buf.data() + pos + j);
            auto it = py_table.find(idx);
            if (it == py_table.end() || it->second.empty()) {
                py_ok = false;
                break;
            }
            if (!py_phrase.empty()) py_phrase.push_back(' ');
            py_phrase.append(it->second);
        }
        pos += py_bytes;

        for (std::uint16_t k = 0; k < same_count; ++k) {
            if (pos + 2 > buf.size()) {
                pos = buf.size();
                break;
            }
            const std::uint16_t word_bytes = read_le16(buf.data() + pos);
            pos += 2;
            if (pos + word_bytes + 2 > buf.size()) {
                pos = buf.size();
                break;
            }
            std::string word = decode_utf16le(buf.data() + pos, word_bytes, true);
            pos += word_bytes;
            const std::uint16_t ext_len = read_le16(buf.data() + pos);
            pos += 2;
            if (pos + ext_len > buf.size()) {
                pos = buf.size();
                break;
            }
            std::uint32_t freq = 100;
            if (ext_len >= 2) {
                const std::uint16_t raw_freq = read_le16(buf.data() + pos);
                freq = raw_freq > 0 ? static_cast<std::uint32_t>(raw_freq) : 1u;
            }
            pos += ext_len;
            if (py_ok) {
                collector.add(word, py_phrase, freq);
            } else {
                ++collector.skipped;
            }
        }
        if (collector.rows.size() >= max_pack_entries) break;
    }

    if (collector.rows.empty()) {
        res.error = "未能从搜狗细胞词库解析出有效词条";
        return res;
    }
    res.ok = true;
    res.imported = collector.rows.size();
    res.skipped = collector.skipped;
    return res;
}

LexiconImportResult parse_text_dict(const std::vector<std::uint8_t> &buf,
                                    const std::filesystem::path &source,
                                    bool is_yaml,
                                    PackCollector &collector) {
    LexiconImportResult res;
    res.format = is_yaml ? "yaml" : "tsv";

    std::string_view full(reinterpret_cast<const char *>(buf.data()), buf.size());
    bool in_meta = false;
    bool saw_data = false;
    std::size_t line_no = 0;
    std::size_t offset = 0;

    while (offset < full.size()) {
        const auto nl = full.find('\n', offset);
        std::string_view line = (nl == std::string_view::npos)
            ? full.substr(offset)
            : full.substr(offset, nl - offset);
        offset = (nl == std::string_view::npos) ? full.size() : nl + 1;
        ++line_no;
        if (line_no == 1 && line.starts_with("\xef\xbb\xbf")) line.remove_prefix(3);
        line = trim_sv(line);
        if (line.empty() || line.front() == '#') continue;

        if (!saw_data && !in_meta && line == "---") {
            in_meta = true;
            res.format = "yaml";
            continue;
        }
        if (in_meta) {
            if (line == "...") {
                in_meta = false;
            } else if (line.starts_with("name:")) {
                std::string_view val = trim_sv(line.substr(5));
                if (val.size() >= 2 &&
                    ((val.front() == '"' && val.back() == '"') ||
                     (val.front() == '\'' && val.back() == '\''))) {
                    val = val.substr(1, val.size() - 2);
                }
                res.title = std::string(val);
            }
            continue;
        }

        saw_data = true;
        if (line.size() > 16384) {
            ++collector.skipped;
            continue;
        }
        const auto first_tab = line.find('\t');
        if (first_tab == std::string_view::npos) {
            ++collector.skipped;
            continue;
        }
        const auto second_tab = line.find('\t', first_tab + 1);
        const std::string_view word = trim_sv(line.substr(0, first_tab));
        const std::string_view py = (second_tab == std::string_view::npos)
            ? trim_sv(line.substr(first_tab + 1))
            : trim_sv(line.substr(first_tab + 1, second_tab - first_tab - 1));
        std::uint32_t freq = 100;
        if (second_tab != std::string_view::npos) {
            const auto third_tab = line.find('\t', second_tab + 1);
            const std::string_view weight = (third_tab == std::string_view::npos)
                ? trim_sv(line.substr(second_tab + 1))
                : trim_sv(line.substr(second_tab + 1, third_tab - second_tab - 1));
            if (!weight.empty()) {
                if (weight.back() == '%') {
                    freq = 100;
                } else {
                    std::uint32_t parsed_val = 0;
                    const auto parsed = std::from_chars(weight.data(), weight.data() + weight.size(), parsed_val);
                    if (parsed.ec == std::errc{} && parsed.ptr == weight.data() + weight.size() && parsed_val > 0) {
                        freq = parsed_val;
                    }
                }
            }
        }
        collector.add(word, py, freq);
        if (collector.rows.size() >= max_pack_entries) break;
    }

    sanitize_title(res.title, source);
    if (collector.rows.empty()) {
        res.error = "词库文件未包含有效词条（需为 UTF-8 制表符分隔的 词条\\t拼音[\\t词频] 或有效的 Rime/搜狗词库）";
        return res;
    }
    res.ok = true;
    res.imported = collector.rows.size();
    res.skipped = collector.skipped;
    return res;
}

}  // namespace

LexiconImportResult import_lexicon_file(const std::filesystem::path &source,
                                        const std::filesystem::path &output_tsv,
                                        std::string_view format_hint) {
    LexiconImportResult result;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec) || ec) {
        result.error = "找不到词库文件";
        return result;
    }
    const auto file_size = std::filesystem::file_size(source, ec);
    if (ec || file_size == 0 || file_size > max_source_bytes) {
        result.error = "词库文件为空或超过 32 MiB 限制";
        return result;
    }
    std::ifstream ifs(source, std::ios::binary);
    if (!ifs) {
        result.error = "无法读取词库文件";
        return result;
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(file_size));
    if (!ifs.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()))) {
        result.error = "读取词库文件失败";
        return result;
    }

    std::string fmt = to_lower_ascii(format_hint);
    if (fmt.empty() || fmt == "auto") {
        const std::string ext = to_lower_ascii(source.extension().string());
        if (is_scel_header(buf) || ext == ".scel") fmt = "scel";
        else if (ext == ".yaml" || ext == ".yml") fmt = "yaml";
        else fmt = "tsv";
    }

    PackCollector collector;
    if (fmt == "scel") {
        result = parse_scel(buf, source, collector);
    } else if (fmt == "yaml" || fmt == "tsv") {
        result = parse_text_dict(buf, source, fmt == "yaml", collector);
    } else {
        result.error = "不支持的词库格式，仅支持 scel / yaml / tsv";
        return result;
    }
    if (!result.ok) return result;

    const std::string tsv = collector.serialize();
    std::string write_error;
    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(tsv.data()), tsv.size());
    if (!storage::atomic_write(output_tsv, bytes, write_error)) {
        result.ok = false;
        result.error = write_error.empty() ? "写入归一化词表失败" : write_error;
        return result;
    }
    return result;
}

}  // namespace spinel::ime
