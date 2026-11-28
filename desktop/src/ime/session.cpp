#include "session.hpp"

#include <algorithm>
#include <stdexcept>

namespace spinel::ime {

Session::Session(const Decoder &decoder, std::size_t page_size)
    : decoder_(decoder), page_size_(page_size) {
    if (page_size == 0 || page_size > 9) throw std::invalid_argument("candidate page size must be between 1 and 9");
}

void Session::clear() {
    input_.clear();
    cursor_ = 0;
    selected_ = 0;
    candidates_.clear();
    ++revision_;
}

void Session::focus_out() {
    clear();
}

void Session::refresh() {
    candidates_ = decoder_.decode(input_, max_candidates);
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
    auto result = commit(input_);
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
        if (input_.size() >= max_input_bytes) return {true, {}, true};
        std::string next = input_;
        next.insert(cursor_, 1, character);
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
            }
            break;
        case Key::Delete:
            if (cursor_ < input_.size()) {
                input_.erase(cursor_, 1);
                refresh();
            }
            break;
        case Key::Left:
            if (cursor_ > 0) --cursor_;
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
            return commit(candidates_[page() * page_size_ + index].text);
        }
        case Key::Space:
            return commit(candidates_.empty() ? input_ : candidates_[selected_].text);
        case Key::Enter:
            return commit(input_);
        case Key::Escape:
            clear();
            break;
        default:
            return {};
    }
    return {true, {}, false};
}

}  // namespace spinel::ime
