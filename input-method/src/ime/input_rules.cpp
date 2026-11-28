#include "input_rules.hpp"
#include <xkbcommon/xkbcommon-keysyms.h>

namespace spinel::ime {

Key composition_key(std::uint32_t symbol, std::uint32_t character, bool composing) {
    if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
        (character == '\'' && composing)) return Key::Character;
    if (character >= '0' && character <= '9') return Key::Digit;
    if (composing && character == '-') return Key::PreviousPage;
    if (composing && character == '=') return Key::NextPage;
    switch (symbol) {
        case XKB_KEY_BackSpace: return Key::Backspace;
        case XKB_KEY_Delete: return Key::Delete;
        case XKB_KEY_Left: return Key::Left;
        case XKB_KEY_Right: return Key::Right;
        case XKB_KEY_Home: return Key::Home;
        case XKB_KEY_End: return Key::End;
        case XKB_KEY_Up: return Key::PreviousCandidate;
        case XKB_KEY_Down: return Key::NextCandidate;
        case XKB_KEY_Page_Up: return Key::PreviousPage;
        case XKB_KEY_Page_Down: return Key::NextPage;
        case XKB_KEY_space: return Key::Space;
        case XKB_KEY_Return: case XKB_KEY_KP_Enter: return Key::Enter;
        case XKB_KEY_Escape: return Key::Escape;
        default: return Key::Other;
    }
}

std::string chinese_punctuation(std::uint32_t character, bool decimal_point,
                               bool &single_quote, bool &double_quote) {
    switch (character) {
        case ',': return "，";
        case '.': return decimal_point ? "." : "。";
        case '?': return "？";
        case '!': return "！";
        case ':': return "：";
        case ';': return "；";
        case '(': return "（";
        case ')': return "）";
        case '[': return "【";
        case ']': return "】";
        case '<': return "《";
        case '>': return "》";
        case '"': double_quote = !double_quote; return double_quote ? "“" : "”";
        case '\'': single_quote = !single_quote; return single_quote ? "‘" : "’";
        default: return {};
    }
}

}  // namespace spinel::ime
