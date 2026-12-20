#pragma once

#include "decoder.hpp"

#include <cstdint>
#include <span>

namespace spinel::ime {

enum class Key {
    Character, Digit, Backspace, Delete, Left, Right, Home, End,
    PreviousCandidate, NextCandidate, PreviousPage, NextPage,
    Space, Enter, Escape, Other
};

struct KeyResult {
    bool consumed = false;
    std::string committed;
    bool rejected = false;
    std::string learning_query{};
    std::string learning_text{};
    std::string prev_committed{};
};

class Session {
public:
    explicit Session(const Decoder &decoder, std::size_t page_size = 7);
    KeyResult handle(Key key, char character = 0);
    KeyResult set_chinese(bool enabled);
    KeyResult finalize();
    void set_page_size(std::size_t page_size);
    void focus_out();

    bool chinese() const { return chinese_; }
    bool composing() const { return !input_.empty() || !segments_.empty(); }
    const std::string &input() const { return input_; }
    const std::string &converted() const { return converted_; }
    std::string raw_input() const;
    std::string preedit() const { return converted_ + input_; }
    std::size_t cursor() const { return cursor_; }
    std::size_t selected() const { return selected_; }
    std::size_t page() const { return selected_ / page_size_; }
    std::uint64_t revision() const { return revision_; }
    std::span<const Candidate> candidates() const { return candidates_; }
    std::span<const Candidate> candidate_page() const;

private:
    void refresh();
    void clear();
    KeyResult commit(std::string text);
    KeyResult select(std::size_t index);
    void unselect();

    const Decoder &decoder_;
    std::size_t page_size_;
    std::string input_;
    std::size_t cursor_ = 0;
    std::size_t selected_ = 0;
    std::uint64_t revision_ = 0;
    bool chinese_ = true;
    std::vector<Candidate> candidates_;
    struct Segment { std::string text, raw; };
    std::vector<Segment> segments_;
    std::string converted_;
    std::string last_committed_;
};

}  // namespace spinel::ime
