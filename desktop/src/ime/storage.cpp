#include "storage.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace spinel::ime::storage {

std::uint32_t crc32(std::span<const std::uint8_t> data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t i = 0; i < values.size(); ++i) {
            auto value = i;
            for (int bit = 0; bit < 8; ++bit) value = (value >> 1) ^ (0xedb88320u & (0u - (value & 1u)));
            values[i] = value;
        }
        return values;
    }();
    std::uint32_t result = 0xffffffffu;
    for (const auto byte : data) result = table[(result ^ byte) & 255] ^ (result >> 8);
    return ~result;
}

std::uint32_t get32(const std::uint8_t *data) {
    return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) | (static_cast<std::uint32_t>(data[3]) << 24);
}

std::uint64_t get64(const std::uint8_t *data) {
    return get32(data) | (static_cast<std::uint64_t>(get32(data + 4)) << 32);
}

void put32(Bytes &data, std::size_t offset, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) data.at(offset + i) = static_cast<std::uint8_t>(value >> (8 * i));
}

void put64(Bytes &data, std::size_t offset, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) data.at(offset + i) = static_cast<std::uint8_t>(value >> (8 * i));
}

void append32(Bytes &data, std::uint32_t value) {
    const auto offset = data.size();
    data.resize(offset + 4);
    put32(data, offset, value);
}

bool atomic_write(const std::filesystem::path &path, std::span<const std::uint8_t> data, std::string &error) {
    std::error_code ec;
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    std::filesystem::create_directories(parent, ec);
    if (ec) { error = ec.message(); return false; }
    std::string temporary = (parent / (path.filename().string() + ".tmp.XXXXXX")).string();
    const int fd = mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0) { error = std::strerror(errno); return false; }
    bool ok = true;
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto written = write(fd, data.data() + offset, data.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { error = std::strerror(errno); ok = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (ok && fsync(fd) != 0) { error = std::strerror(errno); ok = false; }
    if (close(fd) != 0 && ok) { error = std::strerror(errno); ok = false; }
    if (ok && rename(temporary.c_str(), path.c_str()) != 0) { error = std::strerror(errno); ok = false; }
    if (!ok) { unlink(temporary.c_str()); return false; }
    const int directory = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) { error = std::strerror(errno); return false; }
    ok = fsync(directory) == 0;
    if (!ok) error = std::strerror(errno);
    close(directory);
    return ok;
}

}  // namespace spinel::ime::storage
