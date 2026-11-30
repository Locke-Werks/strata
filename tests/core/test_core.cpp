#include <catch2/catch_test_macros.hpp>

#include <array>

#include "strata/bytesource.hpp"
#include "strata/model.hpp"

using namespace strata;

TEST_CASE("Reader reads big and little endian, flags overrun") {
    std::array<uint8_t, 6> d{0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    auto src = ByteSource::fromMemory(d);
    Reader r(*src, 0, src->size());
    CHECK(r.u16be() == 0x0102);
    CHECK(r.u16le() == 0x0403);
    CHECK(r.ok());
    CHECK(r.u32be() == 0);
    CHECK_FALSE(r.ok());
}

TEST_CASE("BitReader decodes Exp-Golomb") {
    // 1 -> 0, 010 -> 1, 011 -> 2, 00100 -> 3
    std::array<uint8_t, 2> d{0b10100110, 0b01000000};
    BitReader b(d);
    CHECK(b.ue() == 0);
    CHECK(b.ue() == 1);
    CHECK(b.ue() == 2);
    CHECK(b.ue() == 3);
}

TEST_CASE("unescapeRbsp strips emulation prevention") {
    std::array<uint8_t, 5> d{0x00, 0x00, 0x03, 0x01, 0xff};
    CHECK(unescapeRbsp(d) == std::string("\x00\x00\x01\xff", 4));
}

TEST_CASE("Node path and lazy expansion") {
    Node root;
    root.name = "file";
    root.range = {0, 100};
    auto& a = root.addChild("box", "moov", {0, 50});
    a.expanded = false;
    a.expand = [](Node& n) {
        n.addChild("box", "trak", {8, 10});
        n.addChild("box", "trak", {18, 10});
    };
    REQUIRE(a.children.empty());
    a.ensureExpanded();
    REQUIRE(a.children.size() == 2);
    CHECK(a.children[1]->path() == "/moov/trak[1]");
}
