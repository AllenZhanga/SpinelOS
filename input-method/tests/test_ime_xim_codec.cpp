#include "ime/xim_protocol.hpp"
#include <algorithm>
#include <array>
#include <iostream>
#include <random>

using namespace spinel::ime::xim;
namespace {
void require(bool ok) { if (!ok) throw std::runtime_error("XIM codec assertion failed"); }
template<class Function> void reject(Function function) { bool failed = false; try { function(); } catch (const ProtocolError &) { failed = true; } require(failed); }
}

int main() {
    try {
        for (const auto order : {Order::Little, Order::Big}) {
            Writer body(order); body.u8(0x42); body.u16(0x1234); body.u32(0x89abcdef); body.string("xyz"); body.align();
            const auto packet = body.packet(31);
            const std::array<std::uint8_t,12> expected = order == Order::Little ?
                std::array<std::uint8_t,12>{0x42,0x34,0x12,0xef,0xcd,0xab,0x89,'x','y','z',0,0} :
                std::array<std::uint8_t,12>{0x42,0x12,0x34,0x89,0xab,0xcd,0xef,'x','y','z',0,0};
            require(std::ranges::equal(body.data, expected));
            require(packet.size() == 16 && packet_size(packet, order) == packet.size() && packet[0] == 31 && packet[1] == 0);
            require(packet[order == Order::Little ? 2 : 3] == 3);
            Reader read{std::span(packet).subspan(4), order};
            require(read.u8() == 0x42 && read.u16() == 0x1234 && read.u32() == 0x89abcdef && read.string(3) == "xyz"); read.align(); read.finish();
            reject([&] { read.u8(); });
            Writer attributes_out(order); const std::array<std::uint8_t, 3> value{1,2,3};
            attribute(attributes_out, 7, value); attribute(attributes_out, 9, {});
            const auto list = attributes(attributes_out.data, order);
            require(list.size() == 2 && list[0].id == 7 && std::ranges::equal(list[0].value, value) && list[1].value.empty());
            auto truncated = attributes_out.data; truncated.pop_back(); reject([&] { attributes(truncated, order); });
            attribute(attributes_out, 7, value); reject([&] { attributes(attributes_out.data, order); });
            Writer oversized(order); oversized.zeros(max_packet_bytes); reject([&] { oversized.u8(0); }); reject([&] { oversized.packet(60); });
            Writer maximum(order); maximum.zeros(max_packet_bytes - 4); require(maximum.packet(60).size() == max_packet_bytes);
            std::array<std::uint8_t,4> header{60,0,255,255}; reject([&] { packet_size(header, order); });
            std::mt19937 random(0x58494d);
            for (int i = 0; i < 10000; ++i) {
                Bytes data(random() % 256); for (auto &byte : data) byte = random();
                try { attributes(data, order); } catch (const ProtocolError &) {}
                try { packet_size(data, order); } catch (const ProtocolError &) {}
            }
        }
        require(compound_text("输入法🙂") == "\x1b%G输入法🙂\x1b%@"); require(compound_text({}).empty());
        for (const auto &text : {std::string("\xc0\x80"), std::string("\xed\xa0\x80"), std::string("\xf4\x90\x80\x80"), std::string("a\0b",3), std::string("\x1b%G")}) reject([&] { compound_text(text); });
        reject([] { compound_text(std::string(4001, 'a')); });
        std::cout << "XIM endian, framing, bounds, attribute and UTF-8 codec tests passed\n"; return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
