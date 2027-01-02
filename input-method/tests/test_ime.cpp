#include "ime/session.hpp"
#include "ime/storage.hpp"
#include "ime/user_dictionary.hpp"
#include "ime/preferences.hpp"
#include "ime/input_rules.hpp"
#include "ime/magic_commands.hpp"
#include "ime/bigram_model.hpp"
#include "ime/lexicon_import.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unistd.h>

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
        "你好\tni hao\t100000\n"
        "中国\tzhong guo\t100000\n"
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

    std::istringstream first("---\nname: first\n...\n输入法\tshu ru fa\t10\n");
    std::istringstream second("---\nname: second\n...\n输入法\tshu ru fa\t20\n是\tshi\t5\n");
    std::istream *sources[] = {&first, &second};
    const auto combined = dictionary.load(sources);
    EXPECT(combined.ok && combined.entries == 2 && combined.duplicates == 1);
    EXPECT(dictionary.word(0).frequency == 30);
    std::istringstream good("词\tci\t1\n"), broken("bad\n");
    std::istream *failed_sources[] = {&good, &broken};
    const auto failed = dictionary.load(failed_sources);
    EXPECT(!failed.ok && failed.error_source == 1 && failed.error_line == 1);
    EXPECT(dictionary.size() == 2);
}

void test_decoder() {
    const auto dictionary = fixture();
    const Decoder decoder(dictionary);
    EXPECT(dictionary.matches(PinyinInput{std::string(max_input_bytes + 1, 's'), {}}, 0).empty());
    const auto input_method = decoder.decode("shurufa");
    EXPECT(!input_method.empty());
    if (input_method.empty()) return;
    EXPECT(input_method[0].text == "输入法");
    EXPECT(!input_method[0].completion);
    const auto prefix_choices = decoder.candidates("shurufa");
    EXPECT(std::count_if(prefix_choices.begin(), prefix_choices.end(), [](const auto &value) {
        return value.text == "输入";
    }) == 1);
    const auto prefix = std::find_if(prefix_choices.begin(), prefix_choices.end(), [](const auto &value) { return value.text == "输入"; });
    EXPECT(prefix != prefix_choices.end() && prefix->consumed == 5);
    {
        std::istringstream source("安\tan\t1\n阿你\ta ni\t100000\n长\tchang\t1\n长安国\tchang an guo\t100000\n");
        Dictionary alternatives;
        EXPECT(alternatives.load(source).ok);
        for (const auto &[raw, text] : std::vector<std::pair<std::string,std::string>>{{"an","安"}, {"chang","长"}}) {
            const auto choices = Decoder(alternatives).decode(raw);
            EXPECT(!choices.empty() && choices[0].text == text);
        }
        for (const auto &[raw, full, abbreviated] : std::vector<std::tuple<std::string,std::string,std::string>>{
                 {"anzzz","安","阿你"}, {"changzzz","长","长安国"}}) {
            const auto choices = Decoder(alternatives).candidates(raw);
            const auto exact = std::find_if(choices.begin(),choices.end(),[&](const auto &value) { return value.text == full; });
            const auto alias = std::find_if(choices.begin(),choices.end(),[&](const auto &value) { return value.text == abbreviated; });
            EXPECT(exact != choices.end() && alias != choices.end());
            EXPECT(exact < alias);
        }
    }
    EXPECT(decoder.decode("zhongwenshurufa")[0].text == "中文输入法");
    for (const auto &[raw, expected] : std::vector<std::pair<std::string, std::string>>{
             {"nh", "你好"}, {"n'h", "你好"}, {"srf", "输入法"}, {"zg", "中国"},
             {"zwsrf", "中文输入法"}, {"srfnihao", "输入法你好"},
             {"shurf", "输入法"}, {"shurfa", "输入法"}, {"shuruf", "输入法"},
             {"shu'r'f", "输入法"}, {"sh'ru'fa", "输入法"}, {"zhg", "中国"},
             {"zhongg", "中国"}, {"nhao", "你好"}, {"ni'h", "你好"}}) {
        const auto abbreviated = decoder.decode(raw);
        EXPECT(!abbreviated.empty());
        if (!abbreviated.empty()) {
            EXPECT(abbreviated[0].text == expected);
            EXPECT(abbreviated[0].consumed == raw.size());
            EXPECT(!abbreviated[0].completion);
        }
    }
    // Page shortcuts act only on an active composition; literal English and
    // non-composing mathematical expressions must still reach the application.
    Session pages(decoder, 3);
    type(pages, "shi");
    pages.handle(composition_key(0, '=', true));
    EXPECT(pages.page() == 1);
    pages.handle(composition_key(0, '-', true));
    EXPECT(pages.page() == 0);
    EXPECT(composition_key(0, '=', false) == Key::Other);
    EXPECT(composition_key(0, '-', false) == Key::Other);
    EXPECT(composition_key(0, '_', true) == Key::Other);
    pages.handle(Key::Escape);
    type(pages, "srf");
    EXPECT(pages.handle(Key::Space).committed == "输入法");
    EXPECT(decoder.decode("SHUR UFA").empty());
    EXPECT(decoder.decode("SHU RU FA")[0].text == "输入法");
    EXPECT(decoder.decode("xian")[0].text == "先");
    const auto separated = decoder.decode("xi'an");
    EXPECT(!separated.empty());
    EXPECT(separated[0].text == "西安");
    EXPECT(!separated[0].completion);
    EXPECT(decoder.decode("xi'")[0].text == "西");
    EXPECT(decoder.decode("shuruf")[0].text == "输入法");
    EXPECT(!decoder.decode("shuruf")[0].completion); // Final f is now a valid initial.
    EXPECT(decoder.decode("shur")[0].text == "输入");
    EXPECT(decoder.decode("shuruf'")[0].text == "输入法");
    for (const auto raw : {"shuraf", "sh'ur'f"}) {
        const auto candidates = decoder.decode(raw);
        EXPECT(std::none_of(candidates.begin(), candidates.end(), [](const auto &value) { return value.text == "输入法"; }));
    }
    EXPECT(decoder.decode("nv")[0].text == "女");
    EXPECT(decoder.decode("lve")[0].text == "略");
    EXPECT(decoder.decode("lue")[0].text == "略");
    {
        std::istringstream source("策略\tce lue\t100000\n略微\tlve wei\t100000\n虐待\tnue dai\t100000\n绿额\tlv e\t1\n鲁俄\tlu e\t1\n略虐\tlve nue\t100000\n");
        Dictionary spelling;
        EXPECT(spelling.load(source).ok);
        for (const auto &[raw, expected] : std::vector<std::pair<std::string,std::string>>{
                 {"celve","策略"}, {"celue","策略"}, {"lvewei","略微"}, {"luewei","略微"},
                 {"nvedai","虐待"}, {"nuedai","虐待"}, {"lvew","略微"}, {"luew","略微"},
                 {"lvenve","略虐"}, {"luenue","略虐"}}) {
            const auto choices = Decoder(spelling).decode(raw);
            EXPECT(!choices.empty() && choices[0].text == expected);
        }
        const auto separated = Decoder(spelling).decode("lu'e");
        EXPECT(!separated.empty() && separated[0].text == "鲁俄");
        const auto separate_v = Decoder(spelling).decode("lv'e");
        EXPECT(!separate_v.empty() && separate_v[0].text == "绿额");
        EXPECT(Decoder(spelling).decode("l'ue").empty());
    }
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
        EXPECT(session.raw_input().size() <= max_input_bytes);
        EXPECT(session.candidates().size() <= max_candidates);
        EXPECT(session.candidates().empty() || session.selected() < session.candidates().size());
    }
}

void test_segment_selection() {
    const auto dictionary = fixture();
    const Decoder decoder(dictionary);
    Session session(decoder);
    const auto select = [&](std::string_view text) {
        for (std::size_t i = 0; i < session.candidates().size(); ++i) {
            if (session.candidates()[session.selected()].text == text) return session.handle(Key::Space);
            session.handle(Key::NextCandidate);
        }
        EXPECT(false);
        return KeyResult{};
    };
    type(session, "s'r'fzzz");
    EXPECT(select("输入法").committed.empty());
    EXPECT(session.converted() == "输入法");
    EXPECT(session.input() == "zzz");
    session.handle(Key::Home);
    session.handle(Key::Backspace);
    EXPECT(session.converted().empty());
    EXPECT(session.input() == "s'r'fzzz");
    EXPECT(session.cursor() == 5);
    session.handle(Key::Escape);
    type(session, "srf");
    const auto initials = session.handle(Key::Space);
    EXPECT(initials.committed == "输入法");
    EXPECT(initials.learning_query == "srf");
    type(session, "shu'r'fzzz");
    EXPECT(select("输入法").committed.empty());
    EXPECT(session.converted() == "输入法" && session.input() == "zzz");
    session.handle(Key::Home); session.handle(Key::Backspace);
    EXPECT(session.input() == "shu'r'fzzz" && session.cursor() == 7);
    session.handle(Key::Escape);
    type(session, "shurf");
    const auto mixed = session.handle(Key::Space);
    EXPECT(mixed.committed == "输入法" && mixed.learning_query == "shurf");
    type(session, "zhongwenshurufa");
    EXPECT(select("中文").committed.empty());
    EXPECT(session.converted() == "中文");
    EXPECT(session.input() == "shurufa");
    EXPECT(session.raw_input() == "zhongwenshurufa");
    EXPECT(session.preedit() == "中文shurufa");
    session.handle(Key::Home);
    session.handle(Key::Backspace);
    EXPECT(session.converted().empty());
    EXPECT(session.input() == "zhongwenshurufa");
    EXPECT(session.cursor() == 8);
    select("中文");
    EXPECT(select("输入").committed.empty());
    EXPECT(session.converted() == "中文输入");
    EXPECT(session.input() == "fa");
    const auto committed = select("法");
    EXPECT(committed.committed == "中文输入法");
    EXPECT(committed.learning_query == "zhongwenshurufa");
    EXPECT(!session.composing());
    type(session, "zhongwenshurufa");
    select("中文");
    const auto raw = session.handle(Key::Enter);
    EXPECT(raw.committed == "zhongwenshurufa");
    EXPECT(raw.learning_query.empty());
    type(session, "shurufazzz");
    select("输入法");
    EXPECT(session.preedit() == "输入法zzz");
    EXPECT(session.set_chinese(false).committed == "shurufazzz");
    session.set_chinese(true);
    type(session, "shurufa" + std::string(max_input_bytes - 7, 'z'));
    select("输入法");
    EXPECT(session.handle(Key::Character, 'z').rejected);
    EXPECT(session.raw_input().size() == max_input_bytes);
    session.handle(Key::Escape);
    EXPECT(session.preedit().empty());

    Dictionary oversized;
    std::istringstream long_words(std::string(256, 'x') + "\ta\t1\n");
    EXPECT(oversized.load(long_words).ok);
    const Decoder long_decoder(oversized);
    Session bounded(long_decoder);
    type(bounded, std::string(max_input_bytes, 'a'));
    for (int word = 0; word < 15; ++word) EXPECT(!bounded.handle(Key::Space).rejected);
    EXPECT(bounded.handle(Key::Space).rejected);
    EXPECT(bounded.preedit().size() <= max_text_bytes);
    EXPECT(bounded.handle(Key::Enter).committed == std::string(max_input_bytes, 'a'));

    type(session, "shurufazzz");
    const auto unknown = session.finalize();
    EXPECT(unknown.committed == "shurufazzz");
    EXPECT(unknown.learning_query.empty());
    type(session, "shurufa");
    const auto complete = session.finalize();
    EXPECT(complete.committed == "输入法");
    EXPECT(complete.learning_query == "shurufa");
    type(session, "shi");
    session.handle(Key::NextCandidate);
    const auto selected_text = session.candidates()[session.selected()].text;
    EXPECT(session.finalize().committed == selected_text);
}

void test_binary_dictionary() {
    char name[] = "/tmp/spinel-ime-storage.XXXXXX";
    const auto directory = mkdtemp(name);
    EXPECT(directory != nullptr);
    if (!directory) return;
    const auto path = std::filesystem::path(directory) / "system.spindict";
    const auto original = fixture();
    std::string error;
    EXPECT(original.save_binary(path, error));
    Dictionary mapped;
    EXPECT(mapped.load_binary(path).ok);
    EXPECT(mapped.mapped());
    EXPECT(mapped.size() == original.size());
    EXPECT(mapped.total_frequency() == original.total_frequency());
    for (const auto query : {"s", "sh", "shi", "shur", "shuruf", "shurufa", "nh", "n'h", "srf", "zg", "zwsrf", "srfnihao", "zhongwenshurufa", "xi'an", "xian", "xi'", "shuruf'", "nv", "lve",
                            "shurf", "shurfa", "shu'r'f", "sh'ru'fa", "zhg", "zhongg", "nhao", "ni'h", "shuraf", "sh'ur'f", "lue", "lu'e", "lv'e"}) {
        const auto expected = Decoder(original).decode(query, max_candidates);
        const auto actual = Decoder(mapped).decode(query, max_candidates);
        EXPECT(actual.size() == expected.size());
        for (std::size_t i = 0; i < std::min(actual.size(), expected.size()); ++i) {
            EXPECT(actual[i].text == expected[i].text);
            EXPECT(actual[i].score == expected[i].score);
            EXPECT(actual[i].completion == expected[i].completion);
            EXPECT(actual[i].abbreviated == expected[i].abbreviated);
        }
    }
    {
        std::istringstream source("略虐\tlve nue\t1000\n策略\tce lue\t1000\n绿额\tlv e\t1000\n");
        Dictionary aliases, mapped_aliases;
        EXPECT(aliases.load(source).ok);
        const auto alias_path = std::filesystem::path(directory) / "aliases.spindict";
        EXPECT(aliases.save_binary(alias_path, error));
        EXPECT(mapped_aliases.load_binary(alias_path).ok);
        for (const auto raw : {"lvenue", "luenue", "lvenve", "luenve", "lve'nue", "lue'nve", "lue'n", "celve", "celue", "lv'e", "lu'e"}) {
            const auto expected = Decoder(aliases).candidates(raw);
            const auto actual = Decoder(mapped_aliases).candidates(raw);
            EXPECT(actual.size() == expected.size());
            for (std::size_t i = 0; i < std::min(actual.size(), expected.size()); ++i) {
                EXPECT(actual[i].text == expected[i].text && actual[i].score == expected[i].score &&
                       actual[i].completion == expected[i].completion && actual[i].abbreviated == expected[i].abbreviated &&
                       actual[i].consumed == expected[i].consumed);
            }
        }
    }
    std::ifstream input(path, std::ios::binary);
    const storage::Bytes bytes{std::istreambuf_iterator<char>(input), {}};
    const auto reject = [&](storage::Bytes corrupted, bool checksum) {
        if (checksum && corrupted.size() >= 128) {
            storage::put32(corrupted, 44, storage::crc32(std::span(corrupted).subspan(128)));
        }
        EXPECT(storage::atomic_write(path, corrupted, error));
        EXPECT(!mapped.load_binary(path).ok);
        EXPECT(mapped.size() == original.size());
        EXPECT(Decoder(mapped).decode("shurufa")[0].text == "输入法");
    };
    reject({}, false);
    reject(storage::Bytes(bytes.begin(), bytes.begin() + 127), false);
    auto bad = bytes;
    bad.back() ^= 1;
    reject(bad, false);
    for (const auto offset : {8u, 12u, 16u, 24u, 48u, 56u, 64u, 96u, 104u}) {
        bad = bytes;
        storage::put32(bad, offset, 0xffffffffu);
        reject(bad, false);
    }
    bad = bytes;
    storage::put32(bad, 128 + 28, 0); // Empty boundary vector.
    reject(bad, true);
    bad = bytes;
    storage::put32(bad, 128, 0xffffffffu); // Text outside the string section.
    reject(bad, true);
    bad = bytes;
    const auto blob = storage::get64(bytes.data() + 96);
    bad[blob + storage::get32(bytes.data() + 128)] = 0xff;
    reject(bad, true);
    bad = bytes;
    const auto edges = storage::get64(bytes.data() + 72);
    storage::put32(bad, edges + 8, 0); // A cycle back to the root.
    reject(bad, true);
    bad = bytes;
    const auto words = storage::get64(bytes.data() + 80);
    storage::put32(bad, words, static_cast<std::uint32_t>(original.size()));
    reject(bad, true);

    bad = bytes;
    storage::put32(bad, 8, 1);
    storage::put32(bad, 104, 0);
    EXPECT(storage::atomic_write(path, bad, error));
    Dictionary legacy;
    EXPECT(legacy.load_binary(path).ok);
    EXPECT(Decoder(legacy).decode("shurufa")[0].text == "输入法");
    EXPECT(Decoder(legacy).decode("srf").empty());
    EXPECT(legacy.save_binary(path, error));
    Dictionary upgraded;
    EXPECT(upgraded.load_binary(path).ok);
    EXPECT(Decoder(upgraded).decode("srf")[0].text == "输入法");
    EXPECT(Decoder(upgraded).decode("shurf")[0].text == "输入法");

    // Atomic replacement keeps already published mappings valid.
    const Dictionary retained = mapped;
    std::atomic<bool> query_ok{true};
    std::vector<std::jthread> readers;
    for (int reader = 0; reader < 4; ++reader) {
        readers.emplace_back([retained, &query_ok] {
            const Decoder decoder(retained);
            for (int i = 0; i < 2000; ++i) {
                const auto candidates = decoder.decode("zhongwenshurufa");
                if (candidates.empty() || candidates[0].text != "中文输入法") query_ok = false;
            }
        });
    }
    Dictionary replacement;
    std::istringstream changed("新词\tshu ru fa\t1\n");
    EXPECT(replacement.load(changed).ok);
    EXPECT(replacement.save_binary(path, error));
    EXPECT(mapped.load_binary(path).ok);
    EXPECT(Decoder(mapped).decode("shurufa")[0].text == "新词");
    EXPECT(Decoder(retained).decode("shurufa")[0].text == "输入法");
    readers.clear();
    EXPECT(query_ok.load());
    const std::string crc_fixture = "123456789";
    EXPECT(storage::crc32({reinterpret_cast<const std::uint8_t *>(crc_fixture.data()), crc_fixture.size()}) == 0xcbf43926u);
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
}

void test_user_dictionary() {
    char name[] = "/tmp/spinel-ime-learning.XXXXXX";
    const auto directory = mkdtemp(name);
    EXPECT(directory != nullptr);
    if (!directory) return;
    const auto path = std::filesystem::path(directory) / "personal.log";
    const auto system = fixture();
    std::string error;
    {
        UserDictionary user;
        EXPECT(user.open(path).ok);
        UserDictionary contender;
        EXPECT(!contender.open(path).ok);
        EXPECT(Decoder(system, &user).decode("shi")[0].text == "是");
        {
            std::istringstream source("安\tan\t1\n阿你\ta ni\t100000\n");
            Dictionary ambiguous;
            EXPECT(ambiguous.load(source).ok);
            EXPECT(Decoder(ambiguous, &user).decode("an")[0].text == "安");
            EXPECT(user.record("an", "阿你", error));
            EXPECT(Decoder(ambiguous, &user).decode("an")[0].text == "阿你");
            EXPECT(user.undo("an", "阿你", error));
            EXPECT(Decoder(ambiguous, &user).decode("an")[0].text == "安");
        }
        EXPECT(user.record("SHI", "时", error));
        EXPECT(Decoder(system, &user).decode("shi")[0].text == "时");
        EXPECT(user.lookup("shi")[0].count == 1);
        EXPECT(user.record("shi", "时", error));
        EXPECT(user.undo("shi", "时", error));
        EXPECT(user.lookup("shi")[0].count == 1);
        EXPECT(user.undo("shi", "时", error));
        EXPECT(user.lookup("shi").empty());
        EXPECT(!user.undo("shi", "时", error));
        EXPECT(Decoder(system, &user).decode("shi")[0].text == "是");
        EXPECT(user.record("zi ding yi", "自定义", error));
        EXPECT(user.lookup("zi'ding'yi")[0].text == "自定义");
        EXPECT(user.lookup("zidingyi").empty());
        EXPECT(user.record("zidingyi", "自定义", error));
        EXPECT(Decoder(system, &user).decode("zidingyi")[0].text == "自定义");
        EXPECT(!user.record("", "时", error));
        EXPECT(!user.record("shi", "\xff", error));
        EXPECT(user.record("shi", "事", error));
        EXPECT(user.compact(error));
    }
    {
        UserDictionary user;
        const auto loaded = user.open(path);
        EXPECT(loaded.ok && !loaded.recovered_tail);
        EXPECT(user.size() == 3);
        EXPECT(Decoder(system, &user).decode("shi")[0].text == "事");
        EXPECT(user.record("shi", "事", error));
    }
    const auto intact_size = std::filesystem::file_size(path);
    {
        std::ofstream append(path, std::ios::binary | std::ios::app);
        append << "truncated record";
    }
    {
        UserDictionary user;
        const auto loaded = user.open(path);
        EXPECT(loaded.ok && loaded.recovered_tail);
        EXPECT(user.lookup("shi")[0].count == 2);
        EXPECT(std::filesystem::file_size(path) == intact_size);
        EXPECT(std::filesystem::exists(path.string() + ".recovered"));
        EXPECT(user.record("shi", "事", error));
    }
    // Corrupt the final record while retaining all prior complete learning.
    {
        std::fstream data(path, std::ios::in | std::ios::out | std::ios::binary);
        data.seekp(-1, std::ios::end);
        data.put('\xff');
    }
    {
        UserDictionary user;
        const auto loaded = user.open(path);
        EXPECT(loaded.ok && loaded.recovered_tail);
        EXPECT(user.lookup("shi")[0].count == 2);
        // Simulate a failed save without applying the in-memory update.
        std::filesystem::rename(path, path.string() + ".saved");
        std::filesystem::create_directory(path);
        EXPECT(!user.record("shi", "事", error));
        EXPECT(user.lookup("shi")[0].count == 2);
        std::filesystem::remove(path);
        std::filesystem::rename(path.string() + ".saved", path);
        std::filesystem::copy_file(path, path.string() + ".external");
        std::filesystem::rename(path, path.string() + ".saved");
        std::filesystem::rename(path.string() + ".external", path);
        EXPECT(!user.record("shi", "事", error));
        EXPECT(user.lookup("shi")[0].count == 2);
        std::filesystem::remove(path);
        std::filesystem::rename(path.string() + ".saved", path);
        EXPECT(user.clear(error));
        EXPECT(user.size() == 0);
    }
    {
        UserDictionary user;
        EXPECT(user.open(path).ok);
        EXPECT(user.size() == 0);
        EXPECT(user.record_many("shi", "时", 600, error));
        EXPECT(user.lookup("shi")[0].count == 600);
        EXPECT(user.undo("shi", "时", error));
        EXPECT(user.lookup("shi")[0].count == 599);
        EXPECT(!user.record_many("shi", "时", 0, error));
        EXPECT(user.lookup("shi")[0].count == 599);
        EXPECT(user.record_many("shi", "时", std::numeric_limits<std::uint32_t>::max(), error));
        EXPECT(user.record("shi", "时", error));
        EXPECT(user.lookup("shi")[0].count == std::numeric_limits<std::uint32_t>::max());
        EXPECT(user.compact(error));
    }
    {
        UserDictionary user;
        EXPECT(user.open(path).ok);
        EXPECT(user.lookup("shi")[0].count == std::numeric_limits<std::uint32_t>::max());
        EXPECT(user.undo("shi", "时", error));
        EXPECT(user.lookup("shi")[0].count == std::numeric_limits<std::uint32_t>::max() - 1);
    }
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
}

void test_preferences() {
    Preferences preferences;
    std::string error;
    EXPECT(parse_preferences("# input\nversion=1\npage_size=3\nshift_switch=false\nlight=false\n", preferences, error));
    EXPECT(preferences.page_size == 3 && !preferences.shift_switch && !preferences.light && !preferences.fuzzy_pinyin);
    EXPECT(parse_preferences("version=1\npage_size=6\nshift_switch=true\nlight=true\nfuzzy_pinyin=true\nvoice_polish=false\n", preferences, error));
    EXPECT(preferences.page_size == 6 && preferences.shift_switch && preferences.light && preferences.fuzzy_pinyin && !preferences.voice.polish);
    preferences.voice.polish = true;
    EXPECT(parse_preferences("version=1\npage_size=6\nshift_switch=true\nlight=true\nfuzzy_pinyin=true\n", preferences, error));
    EXPECT(preferences.page_size == 6 && preferences.shift_switch && preferences.light && preferences.fuzzy_pinyin && preferences.voice.polish);
    const auto original = preferences;
    for (const auto text : {"page_size=2", "page_size=12", "page_size=5\npage_size=7", "shift_switch=yes", "fuzzy_pinyin=1", "version=2", "unexpected=true"}) {
        EXPECT(!parse_preferences(text, preferences, error));
        EXPECT(preferences == original);
    }
    EXPECT(!parse_preferences(std::string(4097, '#'), preferences, error));
    char temporary[] = "/tmp/spinel-ime-preferences.XXXXXX";
    const auto directory = mkdtemp(temporary);
    EXPECT(directory != nullptr);
    if (!directory) return;
    const auto path = std::filesystem::path(directory) / "input.conf";
    EXPECT(save_preferences(path, preferences, error));
    Preferences loaded;
    EXPECT(load_preferences(path, loaded, error) && loaded == preferences);
    std::filesystem::create_symlink(path, std::filesystem::path(directory) / "link.conf");
    EXPECT(!load_preferences(std::filesystem::path(directory) / "link.conf", loaded, error));
    EXPECT(loaded == preferences);
    std::filesystem::create_directory(std::filesystem::path(directory) / "blocked.conf");
    EXPECT(!save_preferences(std::filesystem::path(directory) / "blocked.conf", {}, error));
    EXPECT(load_preferences(path, loaded, error) && loaded == preferences);
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);

    const auto dictionary = fixture();
    const Decoder decoder(dictionary);
    Session session(decoder, 7);
    type(session, "shi");
    session.handle(Key::NextPage);
    const auto selected = session.candidates()[session.selected()].text;
    const auto revision = session.revision();
    session.set_page_size(3);
    EXPECT(session.preedit() == "shi" && session.revision() > revision);
    EXPECT(session.candidate_page().size() <= 3);
    EXPECT(session.handle(Key::Space).committed == selected);
}

void test_typo_fuzzy_and_partial_ranking() {
    std::istringstream source(
        "的\tde\t50000000\n"
        "电脑\tdian nao\t33035\n"
        "点\tdian\t137956\n"
        "嗯\tn\t31982\n"
        "那\tna\t269381\n"
        "中国\tzhong guo\t106588\n"
        "中文\tzhong wen\t90000\n"
        "输入法\tshu ru fa\t100000\n"
        "喜欢\txi huan\t80000\n"
        "老师\tlao shi\t70000\n"
        "闹事\tnao shi\t5000\n"
        "人民\tren min\t11554\n"
        "人名\tren ming\t3000\n"
        "学习\txue xi\t60000\n"
        "缺\tque\t40000\n"
        "水\tshui\t80000\n"
        "就\tjiu\t150000\n"
        "顺利\tshun li\t45000\n"
        "四\tsi\t90000\n"
        "是\tshi\t100000\n");
    Dictionary text_dict;
    EXPECT(text_dict.load(source).ok);

    char temporary[] = "/tmp/spinel-ime-fuzzy.XXXXXX";
    const auto dir = mkdtemp(temporary);
    EXPECT(dir != nullptr);
    Dictionary binary_dict;
    if (dir) {
        const auto path = std::filesystem::path(dir) / "dict.spindict";
        std::string error;
        EXPECT(text_dict.save_binary(path, error));
        EXPECT(binary_dict.load_binary(path).ok);
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }

    for (const Dictionary *dict : {&text_dict, &binary_dict}) {
        const Decoder plain(*dict);
        const auto diann = plain.decode("diann");
        EXPECT(!diann.empty() && diann[0].text == "电脑" && !diann[0].completion);

        const auto dianna_decode = plain.decode("dianna", max_candidates);
        bool saw_completion = false;
        for (const auto &c : dianna_decode) {
            EXPECT(!saw_completion || c.completion);
            saw_completion |= c.completion;
        }
        const auto dianna_cands = plain.candidates("dianna");
        EXPECT(!dianna_cands.empty() && dianna_cands[0].text == "电脑");

        for (const auto &[raw, expected] : std::vector<std::pair<std::string, std::string>>{
                 {"zhognguo", "中国"}, {"zhognwen", "中文"}, {"xvexi", "学习"},
                 {"qve", "缺"}, {"shuei", "水"}, {"jiou", "就"}, {"shuenli", "顺利"}}) {
            const auto res = plain.decode(raw);
            EXPECT(!res.empty() && res[0].text == expected);
        }
        for (const auto raw : {"shuraf", "sh'ur'f"}) {
            const auto res = plain.decode(raw);
            EXPECT(std::none_of(res.begin(), res.end(), [](const auto &c) { return c.text == "输入法"; }));
        }
        EXPECT(plain.decode("zongguo").empty() || plain.decode("zongguo")[0].text != "中国");

        Decoder fuzzy(*dict, nullptr, nullptr, true);
        const auto fuzz_zong = fuzzy.decode("zongguo");
        EXPECT(!fuzz_zong.empty() && fuzz_zong[0].text == "中国");
        const auto fuzz_suru = fuzzy.decode("surufa");
        EXPECT(!fuzz_suru.empty() && fuzz_suru[0].text == "输入法");
        const auto fuzz_xih = fuzzy.decode("xihuang");
        EXPECT(!fuzz_xih.empty() && fuzz_xih[0].text == "喜欢");
        const auto fuzz_si = fuzzy.decode("si");
        EXPECT(!fuzz_si.empty() && fuzz_si[0].text == "四");

        const auto naoshi = fuzzy.decode("naoshi", 7);
        EXPECT(!naoshi.empty() && naoshi[0].text == "闹事");
        EXPECT(std::any_of(naoshi.begin(), naoshi.end(), [](const auto &c) { return c.text == "老师"; }));

        const auto renming = fuzzy.decode("renming", 7);
        EXPECT(!renming.empty() && renming[0].text == "人名");
        EXPECT(std::any_of(renming.begin(), renming.end(), [](const auto &c) { return c.text == "人民"; }));
    }
}

void test_magic_commands() {
    std::string out;
    EXPECT(evaluate_magic_calc("(1920*1080)/4", out) && out == "518400");
    EXPECT(evaluate_magic_calc("2^10 + 24", out) && out == "1048");
    EXPECT(!evaluate_magic_calc("1/0", out));
    EXPECT(!evaluate_magic_calc("abc", out));

    const auto cmd8080 = search_magic_local_commands("8080");
    EXPECT(!cmd8080.empty() && cmd8080[0].commit_text == "ss -tulpn | grep :8080");
    EXPECT(!search_magic_local_commands("gpu").empty());

    const auto clip_path = std::filesystem::temp_directory_path() /
                           ("spinel-ime-clip-test-" + std::to_string(getpid()) + ".tsv");
    {
        std::ofstream ofs(clip_path);
        ofs << "1700000001\tghp_secret_token_alpha\n"
            << "1700000002\tmulti\\nline\\tclip\n";
    }
    const auto clip_hits = search_magic_clipboard("token", clip_path.string());
    EXPECT(clip_hits.size() == 1 && clip_hits[0].commit_text == "ghp_secret_token_alpha");
    const auto clip_ml = search_magic_clipboard("multi", clip_path.string());
    EXPECT(clip_ml.size() == 1 && clip_ml[0].commit_text == "multi\nline\tclip");

    MagicSession magic(7);
    magic.set_clipboard_history_path(clip_path.string());
    EXPECT(magic.try_start('/'));
    auto sp = magic.handle_space();
    EXPECT(sp.consumed && sp.committed == "/" && !magic.active());

    // Path literal falls back cleanly on Enter
    EXPECT(magic.try_start('/'));
    for (char c : std::string("etc/hosts")) magic.handle_char(c);
    auto ent = magic.handle_enter();
    EXPECT(ent.consumed && ent.committed == "/etc/hosts" && !magic.active());

    // /calc appends digits instead of picking candidate index, then Space commits evaluated result
    EXPECT(magic.try_start('/'));
    for (char c : std::string("calc 3+4*2")) magic.handle_char(c);
    auto calc_commit = magic.handle_space();
    EXPECT(calc_commit.consumed && calc_commit.committed == "11");

    // /en + Tab triggers async AI; stale generation is ignored
    EXPECT(magic.try_start('/'));
    for (char c : std::string("en hello")) magic.handle_char(c);
    auto ai_act = magic.handle_tab();
    EXPECT(ai_act.consumed && ai_act.trigger_ai && ai_act.ai_mode == "en" && ai_act.ai_query == "hello");
    // Repeated Tab while loading must be consumed without re-triggering async subprocesses.
    auto repeat_tab = magic.handle_tab();
    EXPECT(repeat_tab.consumed && !repeat_tab.trigger_ai && repeat_tab.ai_generation == 0);
    magic.apply_async_ai_results(ai_act.ai_generation - 1, {"stale"});
    EXPECT(magic.loading_ai());
    magic.apply_async_ai_results(ai_act.ai_generation, {"Hello there!", "Hi!"});
    EXPECT(!magic.loading_ai());
    auto pick_ai = magic.handle_space();
    EXPECT(pick_ai.consumed && pick_ai.committed == "Hello there!");

    std::error_code ec;
    std::filesystem::remove(clip_path, ec);
}

void test_bigrams_and_prefix_association() {
    using namespace spinel::ime;
    std::istringstream dict_src(
        "今天\tjin tian\t500\n"
        "天\ttian\t1000\n"
        "气\tqi\t1000\n"
        "天气\ttian qi\t100\n"
        "添置\ttian zhi\t100\n"
        "填起\ttian qi\t5000\n"
        "输\tshu\t1000\n"
        "输入法\tshu ru fa\t5000\n"
        "人工智能\tren gong zhi neng\t8000\n"
        "人工\tren gong\t10000\n");
    Dictionary dict;
    EXPECT(dict.load(dict_src).ok);

    std::istringstream bg_src("# comment\n今天\t天气\t500\n人工\t智能\t200\n");
    BigramModel bg;
    EXPECT(bg.load(bg_src).ok && bg.size() == 2);
    EXPECT(bg.bonus("今天", "天气") > 2.0);
    EXPECT(bg.bonus("今天", "添置") == 0.0);

    // Without bigram, 填起 (freq 5000) beats 天气 (freq 100); with bigram, 今天+天气 wins.
    Decoder plain(dict);
    EXPECT(plain.decode("jintiantianqi")[0].text == "今天填起");
    Decoder scored(dict, nullptr, nullptr, false, &bg);
    EXPECT(scored.decode("jintiantianqi")[0].text == "今天天气");

    // Session cross-commit context carries last committed word to next query.
    Session sess(scored);
    for (char c : std::string("jintian")) sess.handle(Key::Character, c);
    auto first = sess.handle(Key::Space);
    EXPECT(first.committed == "今天" && first.prev_committed.empty());
    for (char c : std::string("tianqi")) sess.handle(Key::Character, c);
    EXPECT(sess.candidates().front().text == "天气");
    auto second = sess.handle(Key::Space);
    EXPECT(second.committed == "天气" && second.prev_committed == "今天");
    bg.record_session_pair("人工", "智能");
    EXPECT(bg.bonus("人工", "智能") > 2.5);

    // Prefix completions on in-memory & mapped dictionary without displacing exact rank 1.
    const auto p_in = parse_pinyin_input("rengong");
    EXPECT(p_in.has_value());
    auto mem_assoc = dict.prefix_completions(*p_in, 4);
    EXPECT(!mem_assoc.empty() && dict.word(mem_assoc[0]).text == "人工智能");
    auto cands = scored.candidates("rengong", 9);
    EXPECT(!cands.empty() && cands[0].text == "人工");
    EXPECT(std::any_of(cands.begin(), cands.end(), [](const Candidate &c) {
        return c.text == "人工智能" && c.completion;
    }));

    char name[] = "/tmp/spinel-ime-bg.XXXXXX";
    const auto dir = mkdtemp(name);
    EXPECT(dir != nullptr);
    if (!dir) return;
    const auto base_path = std::filesystem::path(dir) / "base.spindict";
    std::string err;
    EXPECT(dict.save_binary(base_path, err));
    Dictionary mapped;
    EXPECT(mapped.load_binary(base_path).ok);
    auto map_assoc = mapped.prefix_completions(*p_in, 4);
    EXPECT(!map_assoc.empty() && mapped.word(map_assoc[0]).text == "人工智能");

    // load_with_base merges extra TSV overlay transactionally.
    std::istringstream extra("大模型\tda mo xing\t9000\n天气\ttian qi\t2000\n");
    std::istream *extras[] = {&extra};
    Dictionary merged;
    EXPECT(merged.load_with_base(base_path, extras).ok);
    EXPECT(merged.size() == dict.size() + 1);
    EXPECT(Decoder(merged).decode("damoxing")[0].text == "大模型");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_lexicon_import() {
    using namespace spinel::ime;
    char name[] = "/tmp/spinel-ime-imp.XXXXXX";
    const auto dir = mkdtemp(name);
    EXPECT(dir != nullptr);
    if (!dir) return;
    const std::filesystem::path root(dir);

    // 1. Rime .dict.yaml with header, comments, % weight, invalid rows
    const auto yaml_src = root / "demo.dict.yaml";
    const auto yaml_out = root / "demo.tsv";
    {
        std::ofstream ofs(yaml_src);
        ofs << "---\nname: \"Demo Rime Pack\"\nversion: \"1.0\"\n...\n"
            << "# comment\n"
            << "微信\twei xin\t500\n"
            << "绿茶\tlv cha\t12%\n"
            << "坏行没有制表符\n"
            << "坏拼音\tbadzzz\t10\n"
            << "微信\twei xin\t300\n";
    }
    auto yres = import_lexicon_file(yaml_src, yaml_out, "auto");
    EXPECT(yres.ok && yres.format == "yaml" && yres.title == "Demo Rime Pack");
    EXPECT(yres.imported == 2 && yres.skipped == 2);
    Dictionary ydict;
    std::ifstream yifs(yaml_out);
    EXPECT(ydict.load(yifs).ok && ydict.size() == 2);
    EXPECT(Decoder(ydict).decode("weixin")[0].text == "微信");

    // 2. Synthetic valid Sougou .scel file
    const auto scel_src = root / "sougou.scel";
    const auto scel_out = root / "sougou.tsv";
    auto append_u16 = [](std::vector<std::uint8_t> &b, std::uint16_t v) {
        b.push_back(static_cast<std::uint8_t>(v & 0xff));
        b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
    };
    auto append_utf16 = [&](std::vector<std::uint8_t> &b, const std::vector<std::uint16_t> &units) {
        for (auto u : units) append_u16(b, u);
    };
    std::vector<std::uint8_t> scel(0x2628, 0);
    const std::uint8_t hdr[] = {0x40, 0x15, 0x00, 0x00, 0x44, 0x43, 0x53, 0x01};
    std::copy(std::begin(hdr), std::end(hdr), scel.begin());
    // Title at 0x130: "词" (0x8BCD) "库" (0x5E93)
    scel[0x130] = 0xcd; scel[0x131] = 0x8b;
    scel[0x132] = 0x93; scel[0x133] = 0x5e;
    // Pinyin table at 0x1540
    scel[0x1540] = 0x9d; scel[0x1541] = 0x01; scel[0x1542] = 0x00; scel[0x1543] = 0x00;
    std::size_t py_off = 0x1544;
    auto write_py = [&](std::uint16_t idx, const char *s) {
        const std::uint16_t len = static_cast<std::uint16_t>(std::strlen(s) * 2);
        scel[py_off] = idx & 0xff; scel[py_off + 1] = idx >> 8;
        scel[py_off + 2] = len & 0xff; scel[py_off + 3] = len >> 8;
        py_off += 4;
        for (const char *p = s; *p; ++p) {
            scel[py_off] = static_cast<std::uint8_t>(*p);
            scel[py_off + 1] = 0;
            py_off += 2;
        }
    };
    write_py(0, "ce");
    write_py(1, "shi");
    // Word block at 0x2628: 1 word "测试" (0x6D4B, 0x8BD5), freq 777
    append_u16(scel, 1);  // same_count
    append_u16(scel, 4);  // py_bytes (2 * u16)
    append_u16(scel, 0);
    append_u16(scel, 1);
    append_u16(scel, 4);  // word_bytes (2 * u16)
    append_utf16(scel, {0x6d4b, 0x8bd5});
    append_u16(scel, 2);  // ext_len
    append_u16(scel, 777);
    {
        std::ofstream ofs(scel_src, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(scel.data()), static_cast<std::streamsize>(scel.size()));
    }
    auto sres = import_lexicon_file(scel_src, scel_out, "auto");
    EXPECT(sres.ok && sres.format == "scel" && sres.title == "词库" && sres.imported == 1);
    Dictionary sdict;
    std::ifstream sifs(scel_out);
    EXPECT(sdict.load(sifs).ok && Decoder(sdict).decode("ceshi")[0].text == "测试");

    // 2b. Modern Sougou .scel (0x45 header -> 0x26c4 word table offset)
    const auto scel45_src = root / "sougou45.scel";
    const auto scel45_out = root / "sougou45.tsv";
    std::vector<std::uint8_t> scel45(0x26c4, 0);
    std::copy(scel.begin(), scel.begin() + 0x2628, scel45.begin());
    scel45[4] = 0x45;
    append_u16(scel45, 1);
    append_u16(scel45, 4);
    append_u16(scel45, 0);
    append_u16(scel45, 1);
    append_u16(scel45, 4);
    append_utf16(scel45, {0x6d4b, 0x8bd5});
    append_u16(scel45, 2);
    append_u16(scel45, 888);
    {
        std::ofstream ofs(scel45_src, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(scel45.data()), static_cast<std::streamsize>(scel45.size()));
    }
    auto s45res = import_lexicon_file(scel45_src, scel45_out, "auto");
    EXPECT(s45res.ok && s45res.format == "scel" && s45res.imported == 1);

    // 3. Reject malformed .scel
    const auto bad_scel = root / "bad.scel";
    {
        std::ofstream ofs(bad_scel, std::ios::binary);
        ofs << "not a scel file";
    }
    EXPECT(!import_lexicon_file(bad_scel, scel_out, "scel").ok);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main() {
    test_dictionary_import();
    test_decoder();
    test_session();
    test_input_sequences();
    test_segment_selection();
    test_binary_dictionary();
    test_user_dictionary();
    test_preferences();
    test_typo_fuzzy_and_partial_ranking();
    test_magic_commands();
    test_bigrams_and_prefix_association();
    test_lexicon_import();
    if (failures) {
        std::cerr << failures << " input method assertion(s) failed\n";
        return 1;
    }
    std::cout << "Spinel input method core tests passed\n";
    return 0;
}
