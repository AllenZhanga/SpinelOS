#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace spinel::ime::storage {

using Bytes = std::vector<std::uint8_t>;
std::uint32_t crc32(std::span<const std::uint8_t> data);
std::uint32_t get32(const std::uint8_t *data);
std::uint64_t get64(const std::uint8_t *data);
void put32(Bytes &data, std::size_t offset, std::uint32_t value);
void put64(Bytes &data, std::size_t offset, std::uint64_t value);
void append32(Bytes &data, std::uint32_t value);
bool atomic_write(const std::filesystem::path &path, std::span<const std::uint8_t> data, std::string &error);

}  // namespace spinel::ime::storage
