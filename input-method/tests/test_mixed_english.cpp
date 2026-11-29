#include "ime/session.hpp"
#include "ime/english_lexicon.hpp"
#include "ime/user_dictionary.hpp"
#include <algorithm>
#include <iostream>
#include <sstream>

using namespace spinel::ime;
int failures = 0;
#define CHECK(value) do { if (!(value)) { std::cerr << "FAIL " << __LINE__ << ": " #value "\n"; ++failures; } } while (0)
void type(Session &session, std::string_view text) {
    for (char letter : text) CHECK(session.handle(Key::Character, letter).consumed);
}
bool has(const std::vector<Candidate> &words, std::string_view text) {
    return std::any_of(words.begin(), words.end(), [&](const auto &word) { return word.text == text; });
}
int main() {
    Dictionary dictionary;
    std::istringstream chinese("安\tan\t1000\n按\tan\t800\n是\tshi\t10000\n时\tshi\t500\n你好\tni hao\t5000\n"
        "输入法\tshu ru fa\t6000\n其他\tqi ta\t4000\n我们\two men\t7000\n和\the\t5000\n使用\tshi yong\t5000\n");
    CHECK(dictionary.load(chinese).ok);
    EnglishLexicon english;
    CHECK(english.load_file(SPINEL_ENGLISH_WORDS).ok && english.size() > 1000);
    const Decoder decoder(dictionary, nullptr, &english);
    for (const auto &[raw, expected] : std::vector<std::pair<std::string, std::string>>{
             {"nvidia", "Nvidia"}, {"Nvidia", "Nvidia"}, {"NVIDIA", "NVIDIA"}, {"amd", "AMD"},
             {"AMD", "AMD"}, {"intel", "Intel"}, {"token", "token"}, {"Token", "Token"}, {"TOKEN", "TOKEN"}, {"hi", "hi"}}) {
        const auto words = decoder.candidates(raw);
        CHECK(!words.empty() && words.front().text == expected && words.front().english);
        Session session(decoder); type(session, raw);
        const auto result = session.handle(Key::Space);
        CHECK(result.committed == expected && result.learning_query == raw && !session.composing());
        type(session, raw); CHECK(session.handle(Key::Enter).committed == raw);
    }
    for (const auto &[raw, text] : std::vector<std::pair<std::string, std::string>>{
             {"shi", "是"}, {"an", "安"}, {"nh", "你好"}, {"srf", "输入法"}, {"qt", "其他"}}) {
        const auto words = decoder.candidates(raw);
        CHECK(!words.empty() && words.front().text == text);
    }
    CHECK(has(decoder.candidates("an"), "an"));
    CHECK(has(decoder.candidates("qt"), "Qt"));
    CHECK(!has(decoder.candidates("shi"), "shift"));
    CHECK(!has(decoder.candidates("an'"), "an"));
    const auto prefix = decoder.candidates("toke");
    CHECK(!prefix.empty() && prefix.front().text == "token" && prefix.front().completion && prefix.front().consumed == 4);
    CHECK(!has(decoder.candidates("sh"), "shift"));
    CHECK(decoder.candidates("token", 0).empty());
    CHECK(decoder.candidates("an", 1).front().text == "安");
    CHECK(decoder.candidates("token", 1).size() == 1);
    const auto many = decoder.candidates("con");
    CHECK(many.size() <= max_candidates && std::count_if(many.begin(), many.end(), [](const auto &word) { return word.english; }) <= 3);
    // Enter and Escape remain explicit literal/cancel operations. Unknown
    // lowercase initials retain Chinese ranking rather than guessing English.
    Session session(decoder);
    type(session, "toke"); CHECK(session.handle(Key::Enter).committed == "toke");
    type(session, "toke"); const auto boundary = session.finalize();
    CHECK(boundary.committed == "toke" && boundary.learning_query.empty());
    type(session, "token"); CHECK(session.handle(Key::Escape).committed.empty() && !session.composing());
    type(session, "token"); CHECK(session.set_chinese(false).committed == "token");
    CHECK(!session.handle(Key::Character, 'a').consumed); session.set_chinese(true);
    type(session, "token"); session.handle(Key::Backspace); CHECK(session.input() == "toke");
    session.handle(Key::Home); session.handle(Key::Delete); CHECK(session.input() == "oke"); session.focus_out();
    // Consecutive Chinese/English words need no mode toggles or new hotkeys.
    type(session, "shurufa"); CHECK(session.handle(Key::Space).committed == "输入法");
    type(session, "intel"); CHECK(session.handle(Key::Digit, '1').committed == "Intel");
    type(session, "token"); CHECK(session.handle(Key::Space).committed == "token");
    UserDictionary user; std::string error;
    Decoder personal(dictionary, &user, &english);
    CHECK(user.record_many("an", "an", 2, error));
    CHECK(personal.candidates("an").front().text == "an");
    CHECK(user.record_many("an", "安", 3, error));
    CHECK(personal.candidates("an").front().text == "安");
    CHECK(user.record_many("token", "Token", 3, error));
    CHECK(personal.candidates("token").front().text == "token");
    CHECK(personal.candidates("TOKEN").front().text == "TOKEN");
    CHECK(user.record_many("toke", "token", 2, error));
    Session remembered(personal); type(remembered, "toke");
    const auto literal = remembered.finalize();
    CHECK(literal.committed == "toke" && literal.learning_query.empty());
    type(remembered, "toke"); CHECK(remembered.handle(Key::Space).committed == "token");
    const Decoder chinese_only(dictionary, &user);
    CHECK(!has(chinese_only.candidates("token"), "Token") && !has(chinese_only.candidates("token"), "token"));
    Session learning(personal); type(learning, "QSP");
    const auto chosen = learning.handle(Key::Space);
    CHECK(chosen.committed == "QSP" && user.record(chosen.learning_query, chosen.committed, error));
    CHECK(personal.candidates("qsp").front().text == "QSP");
    // Loading bad data is transactional; existing English and Chinese survive.
    for (const auto *bad : {"", "hello\t-1\n", "bad-word\t3\n", "emoji🙂\t3\n", "x\t1\n", "hello\t99999999999\n"}) {
        std::istringstream input(bad); const auto size = english.size();
        CHECK(!english.load(input).ok && english.size() == size && has(decoder.candidates("token"), "token"));
    }
    std::istringstream duplicate("Name\t2\nNAME\t3\n"); EnglishLexicon alternate;
    const auto loaded = alternate.load(duplicate);
    CHECK(loaded.ok && loaded.duplicates == 1 && alternate.lookup("name", false)[0].text == "NAME");
    if (!failures) std::cout << "PASS mixed candidates, casing, Chinese priority, completions, learning, editing and lexicon validation\n";
    return failures ? 1 : 0;
}
