#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace spinel::ime {

struct LexiconImportResult {
    bool ok = false;
    std::size_t imported = 0;
    std::size_t skipped = 0;
    std::string format;  // "scel" | "yaml" | "tsv"
    std::string title;   // Extracted from .scel header, YAML name:, or filename stem
    std::string error;
};

LexiconImportResult import_lexicon_file(const std::filesystem::path &source,
                                        const std::filesystem::path &output_tsv,
                                        std::string_view format_hint = "auto");

}  // namespace spinel::ime
