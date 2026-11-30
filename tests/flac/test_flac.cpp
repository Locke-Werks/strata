#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "parsers.hpp"
#include "strata/bytesource.hpp"

using namespace strata;

namespace {

std::vector<uint8_t> loadFlac(const char* name) {
    std::ifstream f(std::string(STRATA_FIXTURES "/media/") + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

struct Parsed {
    std::unique_ptr<ByteSource> src;
    Analysis a;
};

Parsed parseFlac(std::span<const uint8_t> d, Options opt = {}) {
    Parsed p;
    p.src = ByteSource::fromMemory(d);
    p.a.fileSize = p.src->size();
    makeFlacParser()->parse(*p.src, p.a, opt);
    return p;
}

bool hasDiag(const Analysis& a, std::string_view id) {
    for (auto& d : a.diagnostics)
        if (d.id == id) return true;
    return false;
}

void expandAll(Node& n, size_t& budget) {
    if (budget == 0) return;
    --budget;
    n.ensureExpanded();
    for (auto& c : n.children) expandAll(*c, budget);
}

// Offset just past the metadata blocks.
size_t audioStart(const std::vector<uint8_t>& d) {
    size_t pos = 4;
    for (;;) {
        bool last = d[pos] & 0x80;
        size_t len = (d[pos + 1] << 16) | (d[pos + 2] << 8) | d[pos + 3];
        pos += 4 + len;
        if (last) return pos;
    }
}

}  // namespace

TEST_CASE("tagged.flac decodes STREAMINFO, tags and frames", "[flac]") {
    auto d = loadFlac("tagged.flac");
    REQUIRE(d.size() > 100);
    auto p = parseFlac(d);
    CHECK(makeFlacParser()->probe(*p.src) == 100);
    REQUIRE(p.a.streams.size() == 1);
    auto& s = p.a.streams[0];
    CHECK(s.codec == "flac");
    REQUIRE(s.sampleRate);
    REQUIRE(s.channels);
    REQUIRE(s.durationSec);
    CHECK(*s.durationSec > 0.5);
    CHECK(s.tags.at("title") == "Strata Tone");
    CHECK(s.tags.at("artist") == "Locke Werks");
    CHECK(p.a.tags.at("title") == "Strata Tone");

    auto* si = p.a.root->findChild("STREAMINFO");
    REQUIRE(si);
    CHECK(si->range.offset == 4);
    CHECK(si->range.size == 38);
    REQUIRE(si->findField("md5"));
    CHECK(p.a.root->findChild("VORBIS_COMMENT"));

    // Frame index: contiguous, covering the audio, sample numbers rising.
    REQUIRE_FALSE(s.samples.empty());
    CHECK(s.samples.front().offset == audioStart(d));
    for (size_t i = 1; i < s.samples.size(); ++i) {
        CHECK(s.samples[i].offset == s.samples[i - 1].offset + s.samples[i - 1].size);
        CHECK(s.samples[i].dts > s.samples[i - 1].dts);
    }
    CHECK(s.samples.back().offset + s.samples.back().size == d.size());
    CHECK_FALSE(hasDiag(p.a, "flac-crc8-mismatch"));

    auto* frames = p.a.root->findChild("frames");
    REQUIRE(frames);
    CHECK_FALSE(frames->expanded);
    frames->ensureExpanded();
    REQUIRE_FALSE(frames->children.empty());
    auto& f0 = *frames->children[0];
    CHECK(f0.kind == "frame");
    CHECK(f0.findField("crc8")->display.ends_with("(ok)"));
    CHECK(f0.range.offset == s.samples[0].offset);
    CHECK(f0.range.size == s.samples[0].size);
}

TEST_CASE("FLAC structural diagnostics", "[flac]") {
    auto d = loadFlac("tagged.flac");
    REQUIRE(d.size() > 100);
    SECTION("CRC-8 failure") {
        auto first = parseFlac(d);
        auto& smp = first.a.streams[0].samples;
        REQUIRE(smp.size() > 3);
        auto* frames = first.a.root->findChild("frames");
        frames->ensureExpanded();
        REQUIRE(frames->children.size() > 3);
        auto& f2 = *frames->children[2];
        auto g = d;
        size_t crcAt = f2.range.offset + f2.headerSize - 1;
        g[crcAt] ^= 0x5A;
        auto p = parseFlac(g);
        CHECK(hasDiag(p.a, "flac-crc8-mismatch"));
        CHECK(p.a.streams[0].samples.size() == smp.size());
    }
    SECTION("total samples unknown") {
        auto g = d;
        // totalSamples is the low 36 bits of STREAMINFO bytes 10..17 (file offset 18..25).
        g[21] &= 0xF0;
        g[22] = g[23] = g[24] = g[25] = 0;
        auto p = parseFlac(g);
        CHECK(hasDiag(p.a, "flac-total-samples-unknown"));
        REQUIRE(p.a.streams[0].durationSec);  // recovered from the frame index
        CHECK(*p.a.streams[0].durationSec > 0.5);
    }
    SECTION("STREAMINFO not first, seek point past EOF") {
        std::vector<uint8_t> g{'f', 'L', 'a', 'C'};
        // SEEKTABLE with one point far beyond the end.
        g.insert(g.end(), {0x03, 0, 0, 18});
        for (int i = 0; i < 8; ++i) g.push_back(0);
        g.insert(g.end(), {0, 0, 0, 0, 0x7F, 0, 0, 0});
        g.insert(g.end(), {0x10, 0x00});
        // Then the real STREAMINFO onwards, flagged last as in the original.
        g.insert(g.end(), d.begin() + 4, d.end());
        auto p = parseFlac(g);
        CHECK(hasDiag(p.a, "flac-streaminfo-not-first"));
        CHECK(hasDiag(p.a, "flac-seekpoint-past-eof"));
        REQUIRE(p.a.streams.size() == 1);
        CHECK(p.a.streams[0].sampleRate);
    }
    SECTION("garbage is rejected by probe") {
        std::vector<uint8_t> g(100, 0x41);
        auto src = ByteSource::fromMemory(g);
        CHECK(makeFlacParser()->probe(*src) == 0);
    }
}

TEST_CASE("FLAC parser survives every truncation and garbage", "[flac]") {
    auto d = loadFlac("tagged.flac");
    REQUIRE_FALSE(d.empty());
    size_t limit = std::min<size_t>(d.size(), 9000);
    for (size_t n = 0; n <= d.size(); n += (n < limit ? 1 : 211)) {
        auto p = parseFlac(std::span(d.data(), n));
        REQUIRE(p.a.root);
        size_t budget = 2000;
        expandAll(*p.a.root, budget);
        for (auto& s : p.a.streams)
            for (auto& smp : s.samples) REQUIRE(smp.offset + smp.size <= n);
    }
    std::mt19937 rng(99);
    for (int iter = 0; iter < 300; ++iter) {
        std::vector<uint8_t> g(d.begin(), d.begin() + std::min<size_t>(d.size(), 12000));
        if (iter % 3 == 0) {
            for (size_t k = 4; k < g.size(); ++k) g[k] = static_cast<uint8_t>(rng());
        } else {
            for (int k = 0; k < 40; ++k) g[rng() % g.size()] = static_cast<uint8_t>(rng());
        }
        auto p = parseFlac(g);
        size_t budget = 2000;
        expandAll(*p.a.root, budget);
        REQUIRE(p.a.root);
    }
}
