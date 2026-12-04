#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace spinel::ime {

struct MagicCandidate {
    std::string label;        // Text shown in candidate popup
    std::string commit_text;  // Text committed when selected (empty if template/AI trigger)
    std::string fill_buffer;  // If non-empty, replaces input buffer instead of committing
    bool is_ai_trigger = false;
};

struct MagicAction {
    bool consumed = false;
    std::string committed;
    bool trigger_ai = false;
    std::string ai_mode;      // "en" | "zh" | "cmd" | "ai"
    std::string ai_query;
    std::uint64_t ai_generation = 0;
};

/// Safe recursive-descent arithmetic evaluator for `/calc <expr>` (+, -, *, /, %, ^, parentheses).
bool evaluate_magic_calc(const std::string &expr, std::string &out_result);

/// Search clipboard history TSV (`<ts>\t<escaped_text>` per line) with case-insensitive token matching.
std::vector<MagicCandidate> search_magic_clipboard(const std::string &query,
                                                   const std::string &history_path_override = "");

/// Offline command suggestions for `/cmd <query>`.
std::vector<MagicCandidate> search_magic_local_commands(const std::string &query);

class MagicSession {
public:
    explicit MagicSession(std::size_t page_size = 7);

    void set_page_size(std::size_t page_size);
    void set_clipboard_history_path(std::string path) { clipboard_path_override_ = std::move(path); }

    bool active() const { return active_; }
    const std::string &buffer() const { return buffer_; }
    std::string preedit() const;
    std::size_t cursor() const { return preedit().size(); }
    std::size_t selected() const { return selected_; }
    std::size_t page() const { return selected_ / page_size_; }
    std::uint64_t revision() const { return revision_; }
    std::uint64_t generation() const { return generation_; }
    bool loading_ai() const { return loading_ai_; }

    const std::vector<MagicCandidate> &candidates() const { return candidates_; }
    std::vector<std::string> candidate_page_labels() const;
    bool has_previous_page() const { return page() > 0; }
    bool has_next_page() const { return (page() + 1) * page_size_ < candidates_.size(); }
    std::size_t selected_in_page() const { return selected_ - page() * page_size_; }

    void clear();
    bool try_start(char first_char);

    MagicAction handle_char(char ch);
    MagicAction handle_utf8(const std::string &utf8);
    MagicAction handle_backspace();
    MagicAction handle_escape();
    MagicAction handle_space();
    MagicAction handle_enter();
    MagicAction handle_tab();
    MagicAction handle_nav(int delta);  // -1 prev, +1 next
    MagicAction handle_page(int delta); // -1 prev page, +1 next page
    MagicAction handle_click(std::size_t index_in_page);

    void apply_async_ai_results(std::uint64_t gen, const std::vector<std::string> &lines, const std::string &error_hint = "");

private:
    void refresh_local();
    bool allow_digit_shortcut() const;
    MagicAction activate_candidate(std::size_t index);
    bool parse_command(std::string &out_cmd, std::string &out_arg) const;

    std::size_t page_size_ = 7;
    bool active_ = false;
    std::string buffer_;
    std::vector<MagicCandidate> candidates_;
    std::size_t selected_ = 0;
    std::uint64_t revision_ = 0;
    std::uint64_t generation_ = 0;
    bool loading_ai_ = false;
    bool has_ai_results_ = false;
    std::string clipboard_path_override_;
};

}  // namespace spinel::ime
