#pragma once

#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace spinel::ime::xim {

using Bytes = std::vector<std::uint8_t>;
inline constexpr std::size_t max_packet_bytes = 65536;
enum class Order { Little, Big };
class ProtocolError : public std::runtime_error { public: using std::runtime_error::runtime_error; };

class Reader {
    std::span<const std::uint8_t> data_;
    Order order_;
    std::size_t position_ = 0;
public:
    Reader(std::span<const std::uint8_t> data, Order order) : data_(data), order_(order) {}
    std::size_t remaining() const { return data_.size() - position_; }
    std::uint8_t u8();
    std::uint16_t u16();
    std::uint32_t u32();
    std::span<const std::uint8_t> bytes(std::size_t count);
    void skip(std::size_t count) { (void)bytes(count); }
    void align() { skip((4 - position_ % 4) % 4); }
    std::string_view string(std::size_t count) { const auto value = bytes(count); return {reinterpret_cast<const char *>(value.data()), value.size()}; }
    void finish() const { if (remaining()) throw ProtocolError("unexpected XIM payload suffix"); }
};

class Writer {
    Order order_;
public:
    Bytes data;
    explicit Writer(Order order) : order_(order) {}
    void u8(std::uint8_t value);
    void u16(std::uint16_t value);
    void u32(std::uint32_t value);
    void bytes(std::span<const std::uint8_t> value);
    void string(std::string_view value) { bytes({reinterpret_cast<const std::uint8_t *>(value.data()), value.size()}); }
    void zeros(std::size_t count);
    void align() { zeros((4 - data.size() % 4) % 4); }
    Bytes packet(std::uint8_t opcode) const;
};

std::size_t packet_size(std::span<const std::uint8_t> header, Order order);
struct Attribute { std::uint16_t id; std::span<const std::uint8_t> value; };
std::vector<Attribute> attributes(std::span<const std::uint8_t> data, Order order);
void attribute(Writer &output, std::uint16_t id, std::span<const std::uint8_t> value);
void descriptor(Writer &output, std::uint16_t id, std::uint16_t type, std::string_view name);
std::string compound_text(std::string_view utf8);

}  // namespace spinel::ime::xim
