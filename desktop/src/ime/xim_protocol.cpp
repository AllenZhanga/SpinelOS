#include "xim_protocol.hpp"
#include "dictionary.hpp"
#include <algorithm>
#include <set>

namespace spinel::ime::xim {
std::span<const std::uint8_t> Reader::bytes(std::size_t count) {
    if (count > remaining()) throw ProtocolError("truncated XIM payload");
    const auto result = data_.subspan(position_, count); position_ += count; return result;
}
std::uint8_t Reader::u8() { return bytes(1)[0]; }
std::uint16_t Reader::u16() {
    const auto value = bytes(2);
    return order_ == Order::Little ? value[0] | (value[1] << 8) : (value[0] << 8) | value[1];
}
std::uint32_t Reader::u32() {
    const auto value = bytes(4);
    std::uint32_t result = 0;
    for (int i = 0; i < 4; ++i) result |= static_cast<std::uint32_t>(value[i]) << (8 * (order_ == Order::Little ? i : 3 - i));
    return result;
}
void Writer::bytes(std::span<const std::uint8_t> value) {
    if (value.size() > max_packet_bytes - std::min(data.size(), max_packet_bytes)) throw ProtocolError("XIM output is too large");
    data.insert(data.end(), value.begin(), value.end());
}
void Writer::zeros(std::size_t count) {
    if (count > max_packet_bytes - std::min(data.size(), max_packet_bytes)) throw ProtocolError("XIM padding is too large");
    data.resize(data.size() + count, 0);
}
void Writer::u8(std::uint8_t value) { bytes({&value, 1}); }
void Writer::u16(std::uint16_t value) { for (int i = 0; i < 2; ++i) u8(value >> (8 * (order_ == Order::Little ? i : 1 - i))); }
void Writer::u32(std::uint32_t value) { for (int i = 0; i < 4; ++i) u8(value >> (8 * (order_ == Order::Little ? i : 3 - i))); }
Bytes Writer::packet(std::uint8_t opcode) const {
    Writer result(order_); result.u8(opcode); result.u8(0);
    const auto words = (data.size() + 3) / 4;
    if (words * 4 + 4 > max_packet_bytes) throw ProtocolError("XIM packet is too large");
    result.u16(static_cast<std::uint16_t>(words)); result.bytes(data); result.align(); return result.data;
}
std::size_t packet_size(std::span<const std::uint8_t> header, Order order) {
    Reader reader(header, order); reader.skip(2);
    const std::size_t size = 4 + static_cast<std::size_t>(reader.u16()) * 4;
    if (size > max_packet_bytes) throw ProtocolError("XIM packet exceeds its bound");
    return size;
}
std::vector<Attribute> attributes(std::span<const std::uint8_t> data, Order order) {
    Reader reader(data, order);
    std::vector<Attribute> result;
    std::set<std::uint16_t> seen;
    while (reader.remaining()) {
        if (result.size() >= 64) throw ProtocolError("too many XIM attributes");
        const auto id = reader.u16(), size = reader.u16();
        if (!seen.insert(id).second) throw ProtocolError("duplicate XIM attribute");
        result.push_back({id, reader.bytes(size)}); reader.align();
    }
    return result;
}
void attribute(Writer &output, std::uint16_t id, std::span<const std::uint8_t> value) {
    if (value.size() > 65535) throw ProtocolError("XIM attribute is too large");
    output.u16(id); output.u16(value.size()); output.bytes(value); output.align();
}
void descriptor(Writer &output, std::uint16_t id, std::uint16_t type, std::string_view name) {
    if (name.empty() || name.size() > 255) throw ProtocolError("invalid XIM attribute name");
    output.u16(id); output.u16(type); output.u16(name.size()); output.string(name); output.align();
}
std::string compound_text(std::string_view utf8) {
    if (utf8.size() > max_text_bytes) throw ProtocolError("XIM text is too long");
    for (std::size_t at = 0; at < utf8.size();) {
        const auto lead = static_cast<unsigned char>(utf8[at]);
        const std::size_t width = lead < 0x80 ? 1 : lead >= 0xc2 && lead <= 0xdf ? 2 : lead >= 0xe0 && lead <= 0xef ? 3 : lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
        if (!width || width > utf8.size() - at || !valid_dictionary_text(utf8.substr(at, width))) throw ProtocolError("invalid XIM text");
        at += width;
    }
    // XFree86 Compound Text 1.1.xf86.1: ISO-IR-196 UTF-8 and standard return.
    return utf8.empty() ? std::string{} : "\x1b%G" + std::string(utf8) + "\x1b%@";
}

}  // namespace spinel::ime::xim
