#include "session.hpp"

#include <algorithm>
#include <stdexcept>

namespace spinel::ime {

Session::Session(const Decoder &decoder, std::size_t page_size)
    : decoder_(decoder), page_size_(page_size) {
    if (page_size == 0 || page_size > 9) throw std::invalid_argument("candidate page size must be between 1 and 9");
}

void Session::set_page_size(std::size_t page_size) {
    if (page_size == 0 || page_size > 9) throw std::invalid_argument("candidate page size must be between 1 and 9");
    page_size_ = page_size;
    ++revision_;
}

void Session::clear() {
    input_.clear();
    cursor_ = 0;
    selected_ = 0;
    candidates_.clear();
    segments_.clear();
    converted_.clear();
    ++revision_;
}

void Session::focus_out() {
    last_committed_.clear();
    clear();
}

void Session::refresh() {
    candidates_ = decoder_.candidates(input_, max_candidates, last_committed_);
    selected_ = 0;
    ++revision_;
}

KeyResult Session::commit(std::string text) {
    clear();
    return {true, std::move(text), false};
}

KeyResult Session::set_chinese(bool enabled) {
    if (enabled == chinese_) return {};
    chinese_ = enabled;
    last_committed_.clear();
    auto result = commit(raw_input());
    return result;
}

std::string Session::raw_input() const {
    std::string result;
    for (const auto &segment : segments_) result += segment.raw;
    return result + input_;
}

KeyResult Session::finalize() {
    if (!composing()) return {};
    // Punctuation may confirm an exact word, but must not silently extend an
    // English prefix. Completion needs explicit Space/digit confirmation.
    if (selected_ < candidates_.size() && candidates_[selected_].english && candidates_[selected_].completion)
        return commit(converted_ + input_);
    if (selected_ < candidates_.size() && candidates_[selected_].consumed == input_.size()) return select(selected_);
    for (std::size_t i = 0; i < candidates_.size(); ++i) {
        if (candidates_[i].consumed == input_.size() && !(candidates_[i].english && candidates_[i].completion)) return select(i);
    }
    return commit(converted_ + input_);
}

void Session::unselect() {
    if (segments_.empty()) return;
    auto segment = std::move(segments_.back());
    segments_.pop_back();
    converted_.resize(converted_.size() - segment.text.size());
    input_.insert(0, segment.raw);
    cursor_ = segment.raw.size();
    refresh();
}

KeyResult Session::select(std::size_t index) {
    const auto candidate = candidates_.at(index);
    if (candidate.consumed == 0 || candidate.consumed > input_.size()) return {true, {}, true};
    if (converted_.size() + candidate.text.size() + input_.size() - candidate.consumed > max_text_bytes) return {true, {}, true};
    if (candidate.consumed < input_.size()) {
        segments_.push_back({candidate.text, input_.substr(0, candidate.consumed)});
        converted_ += candidate.text;
        input_.erase(0, candidate.consumed);
        cursor_ = input_.size();
        refresh();
        return {true, {}, false};
    }
    const auto query = raw_input();
    const std::string prev_ctx = last_committed_;
    const bool had_segments = !segments_.empty();
    const std::string final_piece = candidate.text;
    auto result = commit(converted_ + candidate.text);
    result.learning_query = query;
    if (!candidate.english) {
        result.prev_committed = prev_ctx;
        const std::string &ctx_word = had_segments ? final_piece : result.committed;
        if (!ctx_word.empty() && ctx_word.size() <= 24) last_committed_ = ctx_word;
        else last_committed_.clear();
    } else {
        last_committed_.clear();
    }
    return result;
}

std::span<const Candidate> Session::candidate_page() const {
    if (candidates_.empty()) return {};
    const auto start = page() * page_size_;
    return std::span<const Candidate>(candidates_).subspan(start, std::min(page_size_, candidates_.size() - start));
}

KeyResult Session::handle(Key key, char character) {
    if (!chinese_) return {};
    if (key == Key::Character) {
        const bool letter = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
        if (!letter && character != '\'') return {};
        if (raw_input().size() >= max_input_bytes) return {true, {}, true};
        std::string next = input_;
        next.insert(cursor_, 1, character);
        if (converted_.size() + next.size() > max_text_bytes) return {true, {}, true};
        if (!parse_pinyin_input(next)) return {true, {}, true};
        input_ = std::move(next);
        ++cursor_;
        refresh();
        return {true, {}, false};
    }
    if (!composing()) return {};
    switch (key) {
        case Key::Backspace:
            if (cursor_ > 0) {
                input_.erase(--cursor_, 1);
                refresh();
            } else unselect();
            break;
        case Key::Delete:
            if (cursor_ < input_.size()) {
                input_.erase(cursor_, 1);
                refresh();
            }
            break;
        case Key::Left:
            if (cursor_ > 0) --cursor_;
            else unselect();
            break;
        case Key::Right:
            if (cursor_ < input_.size()) ++cursor_;
            break;
        case Key::Home:
            cursor_ = 0;
            break;
        case Key::End:
            cursor_ = input_.size();
            break;
        case Key::PreviousCandidate:
            if (!candidates_.empty()) selected_ = (selected_ + candidates_.size() - 1) % candidates_.size();
            break;
        case Key::NextCandidate:
            if (!candidates_.empty()) selected_ = (selected_ + 1) % candidates_.size();
            break;
        case Key::PreviousPage:
            if (page() > 0) selected_ = (page() - 1) * page_size_;
            break;
        case Key::NextPage:
            if ((page() + 1) * page_size_ < candidates_.size()) selected_ = (page() + 1) * page_size_;
            break;
        case Key::Digit: {
            if (character < '1' || character > '9') return {true, {}, true};
            const auto index = static_cast<std::size_t>(character - '1');
            if (index >= candidate_page().size()) return {true, {}, true};
            return select(page() * page_size_ + index);
        }
        case Key::Space:
            return candidates_.empty() ? commit(converted_ + input_) : select(selected_);
        case Key::Enter:
            last_committed_.clear();
            return commit(raw_input());
        case Key::Escape:
            last_committed_.clear();
            clear();
            break;
        default:
            return {};
    }
    ++revision_;
    return {true, {}, false};
}

}  // namespace spinel::ime
