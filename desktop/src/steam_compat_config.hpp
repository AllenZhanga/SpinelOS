#pragma once

#include <charconv>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace spinel::steam {

namespace compat_detail {
struct Node {
    std::string key, value;
    std::size_t value_begin = 0, value_end = 0, close = 0;
    bool object = false;
    std::vector<Node> children;
};

class Parser {
    std::string_view input;
    std::size_t pos = 0;

    void whitespace() {
        for (;;) {
            while (pos < input.size() && std::isspace(static_cast<unsigned char>(input[pos]))) ++pos;
            if (input.substr(pos, 2) != "//") return;
            while (pos < input.size() && input[pos] != '\n') ++pos;
        }
    }

    bool quoted(std::string &value) {
        whitespace();
        if (pos == input.size() || input[pos++] != '"') return false;
        while (pos < input.size()) {
            char ch = input[pos++];
            if (ch == '"') return true;
            if (ch == '\\') {
                if (pos == input.size()) return false;
                ch = input[pos++];
            }
            value += ch;
        }
        return false;
    }

    bool nodes(std::vector<Node> &out, unsigned depth) {
        if (depth > 64) return false;
        for (;;) {
            whitespace();
            if (pos == input.size() || input[pos] == '}') return true;
            Node node;
            if (!quoted(node.key)) return false;
            whitespace();
            if (pos < input.size() && input[pos] == '{') {
                ++pos;
                node.object = true;
                if (!nodes(node.children, depth + 1) || pos == input.size() || input[pos] != '}') return false;
                node.close = pos++;
            } else {
                node.value_begin = pos;
                if (!quoted(node.value)) return false;
                node.value_end = pos;
            }
            out.push_back(std::move(node));
        }
    }

public:
    explicit Parser(std::string_view text) : input(text) {}
    bool parse(std::vector<Node> &out) {
        return input.size() <= 4 * 1024 * 1024 && nodes(out, 0) && pos == input.size();
    }
};

inline bool equal_key(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

// A duplicate key on the path is ambiguous; never rewrite such a config.
inline const Node *unique(const std::vector<Node> &nodes, std::string_view key, bool &valid) {
    const Node *found = nullptr;
    for (const auto &node : nodes) {
        if (!equal_key(node.key, key)) continue;
        if (found) { valid = false; return nullptr; }
        found = &node;
    }
    return found;
}
}  // namespace compat_detail

inline const std::string default_steam_compat_mapping =
    "\n\t\t\t\t\"CompatToolMapping\"\n\t\t\t\t{\n"
    "\t\t\t\t\t\"0\"\n\t\t\t\t\t{\n"
    "\t\t\t\t\t\t\"name\" \"proton_experimental\"\n"
    "\t\t\t\t\t\t\"config\" \"\"\n"
    "\t\t\t\t\t\t\"priority\" \"75\"\n"
    "\t\t\t\t\t}\n\t\t\t\t}\n";

// Only the wildcard priority is capped. Tool names, per-game overrides and all
// unrelated text remain byte-for-byte intact. nullopt means invalid/ambiguous.
inline std::optional<std::string> normalize_steam_compat_config(const std::string &text) {
    using namespace compat_detail;
    std::vector<Node> roots;
    if (!Parser(text).parse(roots)) return std::nullopt;
    bool valid = true;
    const std::vector<Node> *nodes = &roots;
    const Node *steam = nullptr;
    for (const char *key : {"InstallConfigStore", "Software", "Valve", "Steam"}) {
        steam = unique(*nodes, key, valid);
        if (!valid || !steam || !steam->object) return std::nullopt;
        nodes = &steam->children;
    }
    const auto *mapping = unique(*nodes, "CompatToolMapping", valid);
    if (!valid) return std::nullopt;
    std::string result = text;
    if (!mapping) {
        result.insert(steam->close, default_steam_compat_mapping);
        return result;
    }
    if (!mapping->object) return std::nullopt;
    const auto *global = unique(mapping->children, "0", valid);
    if (!valid || (global && !global->object)) return std::nullopt;
    if (!global) return result;  // Preserve an explicitly absent global default.
    const auto *priority = unique(global->children, "priority", valid);
    if (!valid || (priority && priority->object)) return std::nullopt;
    if (!priority) return result;
    unsigned value = 0;
    const auto parsed = std::from_chars(priority->value.data(), priority->value.data() + priority->value.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != priority->value.data() + priority->value.size()) return std::nullopt;
    if (value > 75) result.replace(priority->value_begin, priority->value_end - priority->value_begin, "\"75\"");
    return result;
}

}  // namespace spinel::steam
