#include "ime/session.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {

int failures = 0;

void expect(bool value, const char *expression, int line) {
    if (value) return;
    std::cerr << "[FAIL] test_ime.cpp:" << line << ": " << expression << '\n';
    ++failures;
}

#define EXPECT(value) expect((value), #value, __LINE__)

using namespace spinel::ime;

Dictionary fixture() {
    std::istringstream input(
        "输入法\tshu ru fa\t100000\n"
        "输入\tshu ru\t90000\n"
        "输\tshu\t30000\n"
        "入\tru\t40000\n"
        "法\tfa\t50000\n"
        "中文\tzhong wen\t90000\n"
        "中\tzhong\t60000\n"
        "文\twen\t50000\n"
        "西安\txi an\t15000\n"
        "先\txian\t100000\n"
        "西\txi\t40000\n"
        "安\tan\t40000\n"
        "女\tnv\t40000\n"
        "略\tlve\t40000\n"
        "是\tshi\t100000\n"
        "时\tshi\t90000\n"
        "事\tshi\t80000\n"
        "市\tshi\t70000\n"
        "十\tshi\t60000\n"
        "使\tshi\t50000\n"
        "世\tshi\t40000\n"
        "式\tshi\t30000\n"
        "识\tshi\t20000\n"
        "石\tshi\t10000\n");
    Dictionary dictionary;
    EXPECT(dictionary.load(input).ok);
    return dictionary;
}

void type(Session &session, std::string_view input) {
    for (char letter : input) {
        const auto result = session.handle(Key::Character, letter);
        EXPECT(result.consumed);
        EXPECT(!result.rejected);
        EXPECT(result.committed.empty());
    }
}

void test_dictionary_import() {
    Dictionary dictionary;
    std::istringstream input(
        "\xef\xbb\xbf# Test dictionary\r\n"
        "---\nname: fixture\nversion: '1'\n...\n"
        "输入法\tSHU1 RU4 FA3\t10\n"
        "输入法\tshu ru fa\t20\n"
        "女\tn\xc3\xbc\t1\n"
        "略\tl\xc3\xbc" "e4\n");
    const auto loaded = dictionary.load(input);
    EXPECT(loaded.ok);
    EXPECT(loaded.entries == 3);
    EXPECT(loaded.duplicates == 1);
    EXPECT(dictionary.size() == 3);
    EXPECT(dictionary.total_frequency() == 32);
    if (dictionary.size() != 3) return;
    EXPECT(dictionary.word(0).frequency == 30);
    EXPECT(dictionary.word(0).pronunciation == "shu ru fa");
    EXPECT(dictionary.word(1).letters == "nv");
    EXPECT(dictionary.word(2).letters == "lve");

    std::istringstream invalid("你好\tni hao\t1\n坏\tinvalid\t9\n");
    const auto rejected = dictionary.load(invalid);
    EXPECT(!rejected.ok && rejected.error_line == 2);
    EXPECT(dictionary.size() == 3);
    EXPECT(Decoder(dictionary).decode("shurufa")[0].text == "输入法");

    for (const auto &text : {
             std::string("---\nname: unfinished\n"), std::string("word with no columns\n"),
             std::string("词\tci\t-1\n"), std::string("词\tci\t12%\n"),
             std::string("词\tci\t4294967296\n"), std::string("词\tci\t1\textra\n"),
             std::string("\xc0\xaf\tci\t1\n"), std::string("\xed\xa0\x80\tci\t1\n"),
             std::string("\xf4\x90\x80\x80\tci\t1\n"), std::string("\xf0\x9f\tci\t1\n"),
             std::string("\xc2\x85\tci\t1\n"),
             std::string("# Empty dictionary\n"), std::string(16385, 'x')}) {
        std::istringstream stream(text);
        EXPECT(!dictionary.load(stream).ok);
        EXPECT(dictionary.size() == 3);
    }
    std::istringstream saturated("词\tci\t4294967295\n词\tci\t1\n");
    EXPECT(dictionary.load(saturated).ok);
    EXPECT(dictionary.total_frequency() == std::numeric_limits<std::uint32_t>::max());
    EXPECT(std::isfinite(Decoder(dictionary).decode("ci")[0].score));

    // Rare syllables and supplementary-plane characters occur in real dictionaries.
    std::istringstream rare("𤭢\tcei\t10\n𲰹\tnia\t1\n");
    EXPECT(dictionary.load(rare).ok);
    EXPECT(Decoder(dictionary).decode("cei")[0].text == "𤭢");
    EXPECT(Decoder(dictionary).decode("nia")[0].text == "𲰹");
}

void test_decoder() {
    const auto dictionary = fixture();
    const Decoder decoder(dictionary);
    const auto input_method = decoder.decode("shurufa");
    EXPECT(!input_method.empty());
    if (input_method.empty()) return;
    EXPECT(input_method[0].text == "输入法");
    EXPECT(!input_method[0].completion);
    EXPECT(decoder.decode("zhongwenshurufa")[0].text == "中文输入法");
    EXPECT(decoder.decode("SHUR UFA").empty());
    EXPECT(decoder.decode("SHU RU FA")[0].text == "输入法");
    EXPECT(decoder.decode("xian")[0].text == "先");
    const auto separated = decoder.decode("xi'an");
    EXPECT(separated.size() == 1);
    EXPECT(separated[0].text == "西安");
    EXPECT(decoder.decode("xi'")[0].text == "西");
    EXPECT(decoder.decode("shuruf")[0].text == "输入法");
    EXPECT(decoder.decode("shuruf")[0].completion);
    EXPECT(decoder.decode("shur")[0].text == "输入");
    EXPECT(decoder.decode("shuruf'").empty());
    EXPECT(decoder.decode("nv")[0].text == "女");
    EXPECT(decoder.decode("lve")[0].text == "略");
    EXPECT(decoder.decode("shi", 3).size() == 3);
    EXPECT(decoder.decode("shi", 1000).size() <= max_candidates);
    EXPECT(decoder.decode("shi", 0).empty());
    for (const auto raw : {"", "'shu", "shu''ru", "shu\nru", "shu1", "zzzz", "!", "输入法"}) {
        EXPECT(decoder.decode(raw).empty());
    }
    EXPECT(decoder.decode(std::string(max_input_bytes + 1, 'a')).empty());
    const Dictionary empty;
    EXPECT(Decoder(empty).decode("shi").empty());

    // Every output is unique and exact matches precede syllable completions.
    for (const auto raw : {"s", "sh", "shi", "shur", "shurufa", "xian", "xi'a"}) {
        const auto candidates = decoder.decode(raw, max_candidates);
        std::set<std::string> seen;
        bool saw_completion = false;
        for (const auto &candidate : candidates) {
            EXPECT(seen.insert(candidate.text).second);
            EXPECT(std::isfinite(candidate.score));
            EXPECT(!saw_completion || candidate.completion);
            saw_completion |= candidate.completion;
        }
    }
}

void test_session() {
    const auto dictionary = fixture();
    const Decoder decoder(dictionary);
    Session session(decoder, 3);
    std::string expected;
    for (char letter : std::string("shurufa")) {
        expected += letter;
        const auto result = session.handle(Key::Character, letter);
        EXPECT(result.consumed && !result.rejected && result.committed.empty());
        EXPECT(session.input() == expected);
    }
    EXPECT(session.cursor() == 7);
    EXPECT(session.handle(Key::Space).committed == "输入法");
    EXPECT(!session.composing());
    EXPECT(!session.handle(Key::Space).consumed);
    type(session, "shurfa");
    session.handle(Key::Home);
    for (int i = 0; i < 4; ++i) session.handle(Key::Right);
    EXPECT(session.handle(Key::Character, 'u').consumed);
    EXPECT(session.input() == "shurufa");
    session.handle(Key::Left);
    session.handle(Key::Delete);
    EXPECT(session.input() == "shurfa");
    session.handle(Key::Character, 'u');
    session.handle(Key::End);
    session.handle(Key::Backspace);
    EXPECT(session.input() == "shuruf");
    EXPECT(session.handle(Key::Space).committed == "输入法");

    type(session, "shi");
    EXPECT(session.candidate_page().size() == 3);
    session.handle(Key::NextPage);
    EXPECT(session.page() == 1);
    EXPECT(session.candidate_page()[0].text == "市");
    session.handle(Key::PreviousPage);
    EXPECT(session.page() == 0);
    session.handle(Key::NextCandidate);
    EXPECT(session.selected() == 1);
    session.handle(Key::PreviousCandidate);
    EXPECT(session.selected() == 0);
    EXPECT(session.handle(Key::Digit, '9').rejected);
    EXPECT(session.input() == "shi");
    EXPECT(session.handle(Key::Digit, '2').committed == "时");
    EXPECT(session.candidate_page().empty());

    type(session, "SHURUFA");
    EXPECT(session.handle(Key::Enter).committed == "SHURUFA");
    type(session, "shurufa");
    EXPECT(session.handle(Key::Escape).committed.empty());
    EXPECT(!session.composing());
    EXPECT(session.handle(Key::Character, '\'').rejected);
    EXPECT(!session.composing());
    type(session, "shurufa");
    const auto revision = session.revision();
    session.focus_out();
    EXPECT(session.revision() > revision);
    EXPECT(!session.composing());
    EXPECT(!session.handle(Key::Enter).consumed);
    type(session, "shu");
    EXPECT(session.set_chinese(false).committed == "shu");
    EXPECT(!session.handle(Key::Character, 'h').consumed);
    EXPECT(session.input().empty());
    session.set_chinese(true);
    EXPECT(!session.handle(Key::Other).consumed);
    type(session, std::string(max_input_bytes, 'z'));
    EXPECT(session.handle(Key::Character, 'z').rejected);
    EXPECT(session.input().size() == max_input_bytes);
    EXPECT(session.handle(Key::Enter).committed == std::string(max_input_bytes, 'z'));

    bool rejected_page_size = false;
    try {
        Session invalid(decoder, 0);
    } catch (const std::invalid_argument &) {
        rejected_page_size = true;
    }
    EXPECT(rejected_page_size);
}

void test_input_sequences() {
    const auto dictionary = fixture();
    const Decoder decoder(dictionary);
    Session session(decoder);
    std::uint32_t random = 0x832759;
    for (std::size_t i = 0; i < 5000; ++i) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        const auto key = static_cast<Key>(random % (static_cast<unsigned>(Key::Other) + 1));
        const char character = key == Key::Digit ? static_cast<char>('1' + random % 9)
                                                : static_cast<char>('a' + random % 26);
        session.handle(key, character);
        EXPECT(session.cursor() <= session.input().size());
        EXPECT(session.input().size() <= max_input_bytes);
        EXPECT(session.candidates().size() <= max_candidates);
        EXPECT(session.candidates().empty() || session.selected() < session.candidates().size());
    }
}

}  // namespace

int main() {
    test_dictionary_import();
    test_decoder();
    test_session();
    test_input_sequences();
    if (failures) {
        std::cerr << failures << " input method assertion(s) failed\n";
        return 1;
    }
    std::cout << "Spinel input method core tests passed\n";
    return 0;
}
