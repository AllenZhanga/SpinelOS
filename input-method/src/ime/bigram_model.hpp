#pragma once

#include "dictionary.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <istream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace spinel::ime {

class BigramModel {
public:
    DictionaryLoadResult load(std::istream &input);
    DictionaryLoadResult load_file(const std::filesystem::path &path);
    void record_session_pair(std::string_view prev, std::string_view next);
    double bonus(std::string_view prev, std::string_view next) const;
    std::size_t size() const { return weights_.size(); }
    void clear_session_pairs();

private:
    static std::string make_key(std::string_view prev, std::string_view next);
    std::unordered_map<std::string, std::uint32_t> weights_;
    std::unordered_map<std::string, std::uint32_t> session_counts_;
    std::deque<std::string> session_order_;
};

}  // namespace spinel::ime
