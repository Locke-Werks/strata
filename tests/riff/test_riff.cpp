#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "parsers.hpp"
#include "riff/riff_common.hpp"
#include "strata/bytesource.hpp"

using namespace strata;

namespace {

std::vector<uint8_t> loadRiff(const char* name) {
    std::ifstream f(std::string(STRATA_FIXTURES "/media/") + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

struct Parsed {
    std::unique_ptr<ByteSource> src;
    Analysis a;
};

Parsed parseRiff(std::span<const uint8_t> d, Options opt = {}) {
    Parsed p;
    p.src = ByteSource::fromMemory(d);
    p.a.fileSize = p.src->size();
    makeRiffParser()->parse(*p.src, p.a, opt);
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

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
void put16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x));
    v.push_back(static_cast<uint8_t>(x >> 8));
}
void putId(std::vector<uint8_t>& v, const char* id) { v.insert(v.end(), id, id + 4); }

// Minimal PCM WAVE: 8 kHz mono 16-bit, `samples` frames.
std::vector<uint8_t> makeWave(uint32_t samples, bool withFmt = true) {
    std::vector<uint8_t> v;
    putId(v, "RIFF");
    put32(v, 0);
    putId(v, "WAVE");
    if (withFmt) {
        putId(v, "fmt ");
        put32(v, 16);
        put16(v, 1);
        put16(v, 1);
        put32(v, 8000);
        put32(v, 16000);
        put16(v, 2);
        put16(v, 16);
    }
    putId(v, "data");
    put32(v, samples * 2);
    v.resize(v.size() + samples * 2, 0);
    uint32_t riff = static_cast<uint32_t>(v.size() - 8);
    std::memcpy(v.data() + 4, &riff, 4);
    return v;
}

}  // namespace

TEST_CASE("pcm16.wav decodes fmt and one audio stream", "[riff]") {
    auto d = loadRiff("pcm16.wav");
    REQUIRE(d.size() > 44);
    auto p = parseRiff(d);
    REQUIRE(makeRiffParser()->probe(*p.src) >= 90);
    CHECK(p.a.formatDetail.starts_with("WAVE"));
    REQUIRE(p.a.streams.size() == 1);
    auto& s = p.a.streams[0];
    CHECK(s.kind == StreamKind::Audio);
    CHECK(s.codec == "pcm_s16le");
    REQUIRE(s.sampleRate);
    REQUIRE(s.durationSec);
    CHECK(*s.durationSec > 0.5);
    REQUIRE(s.sampleCount);
    CHECK(*s.sampleCount == static_cast<uint64_t>(*s.durationSec * *s.sampleRate + 0.5));
    auto* riff = p.a.root->findChild("RIFF");
    REQUIRE(riff);
    auto* fmt = riff->findChild("fmt ");
    REQUIRE(fmt);
    CHECK(fmt->headerSize == 8);
    REQUIRE(fmt->findField("formatTag"));
    CHECK(fmt->findField("formatTag")->range->offset == fmt->range.offset + 8);
    auto* data = riff->findChild("data");
    REQUIRE(data);
    CHECK(data->range.end() <= d.size());
    CHECK_FALSE(hasDiag(p.a, "riff-size-mismatch"));
    CHECK_FALSE(hasDiag(p.a, "fmt-missing"));
}

TEST_CASE("surround_extensible.wav reports 6ch 24-bit extensible", "[riff]") {
    auto d = loadRiff("surround_extensible.wav");
    auto p = parseRiff(d);
    REQUIRE(p.a.streams.size() == 1);
    auto& s = p.a.streams[0];
    CHECK(s.codec == "pcm_s24le");
    CHECK(s.channels == 6u);
    CHECK(s.bitsPerSample == 24u);
    CHECK(s.sampleRate == 48000u);
    // ffmpeg writes mask 0x3F (back surrounds) for 6 channels.
    CHECK(s.channelLayout == "5.1");
    CHECK(riff::channelLayoutName(0x60F) == "5.1(side)");
    CHECK(riff::channelLayoutName(0x63F) == "7.1");
    CHECK(riff::channelLayoutName(0x80003) == "FL+FR+bit19");
    CHECK_THAT(*s.durationSec, Catch::Matchers::WithinAbs(1.0, 0.01));
    auto* fmt = p.a.root->findChild("RIFF")->findChild("fmt ");
    REQUIRE(fmt->findField("subFormat"));
    CHECK(fmt->findField("subFormat")->display == "{00000001-0000-0010-8000-00AA00389B71}");
    CHECK(fmt->findField("formatTag")->display.starts_with("0xfffe"));
}

TEST_CASE("basic.avi yields video and audio streams with an index", "[riff]") {
    auto d = loadRiff("basic.avi");
    auto p = parseRiff(d);
    CHECK(p.a.formatDetail.starts_with("AVI"));
    REQUIRE(p.a.streams.size() == 2);
    auto& v = p.a.streams[0];
    CHECK(v.kind == StreamKind::Video);
    CHECK(v.codec == "mjpeg");
    REQUIRE(v.width);
    CHECK(*v.width > 0);
    REQUIRE(v.frameRate);
    CHECK(*v.frameRate > 1.0);
    CHECK_FALSE(v.samples.empty());
    // Every indexed sample points at bytes inside the file.
    for (auto& smp : v.samples) CHECK(smp.offset + smp.size <= d.size());
    CHECK(v.samples.front().key);
    auto& a = p.a.streams[1];
    CHECK(a.kind == StreamKind::Audio);
    CHECK(a.codec == "pcm_s16le");
    auto* hdrl = p.a.root->findChild("RIFF")->findChild("LIST");
    REQUIRE(hdrl);
    CHECK(hdrl->findChild("avih"));
    // movi is lazy until asked.
    Node* movi = nullptr;
    for (auto& c : p.a.root->findChild("RIFF")->children)
        if (c->findField("type") && c->findField("type")->display == "movi") movi = c.get();
    REQUIRE(movi);
    CHECK_FALSE(movi->expanded);
    movi->ensureExpanded();
    CHECK_FALSE(movi->children.empty());
    // frameIndex=false must leave samples empty.
    Options o;
    o.frameIndex = false;
    auto q = parseRiff(d, o);
    CHECK(q.a.streams[0].samples.empty());
}

TEST_CASE("RIFF structural diagnostics", "[riff]") {
    SECTION("fmt missing") {
        auto w = makeWave(10, false);
        auto p = parseRiff(w);
        CHECK(hasDiag(p.a, "fmt-missing"));
        CHECK(p.a.streams.empty());
    }
    SECTION("RIFF size larger than file") {
        auto w = makeWave(100);
        w.resize(w.size() - 50);
        auto p = parseRiff(w);
        CHECK(hasDiag(p.a, "riff-size-mismatch"));
        CHECK(hasDiag(p.a, "data-past-eof"));
        CHECK(p.a.root->findChild("RIFF")->findChild("data")->truncated);
    }
    SECTION("trailing bytes after RIFF") {
        auto w = makeWave(10);
        w.insert(w.end(), {'T', 'A', 'G', '!', 0, 0, 0, 0, 1, 2});
        auto p = parseRiff(w);
        CHECK(hasDiag(p.a, "riff-size-mismatch"));
    }
    SECTION("odd chunk without pad") {
        std::vector<uint8_t> w;
        putId(w, "RIFF");
        put32(w, 0);
        putId(w, "WAVE");
        putId(w, "fmt ");
        put32(w, 16);
        put16(w, 1); put16(w, 1); put32(w, 8000); put32(w, 8000); put16(w, 1); put16(w, 8);
        putId(w, "ICMT");  // odd-sized unknown chunk, pad missing
        put32(w, 3);
        w.insert(w.end(), {'a', 'b', 'c'});
        putId(w, "data");
        put32(w, 4);
        put32(w, 0);
        uint32_t riff = static_cast<uint32_t>(w.size() - 8);
        std::memcpy(w.data() + 4, &riff, 4);
        auto p = parseRiff(w);
        CHECK(hasDiag(p.a, "chunk-missing-pad"));
        CHECK(p.a.root->findChild("RIFF")->findChild("data"));
        REQUIRE(p.a.streams.size() == 1);
        CHECK(p.a.streams[0].codec == "pcm_u8");
    }
    SECTION("RF64 with ds64") {
        std::vector<uint8_t> w;
        putId(w, "RF64");
        put32(w, 0xFFFFFFFF);
        putId(w, "WAVE");
        putId(w, "ds64");
        put32(w, 28);
        size_t ds = w.size();
        w.resize(w.size() + 28, 0);
        putId(w, "fmt ");
        put32(w, 16);
        put16(w, 3); put16(w, 2); put32(w, 48000); put32(w, 384000); put16(w, 8); put16(w, 32);
        putId(w, "data");
        put32(w, 0xFFFFFFFF);
        w.resize(w.size() + 800, 0);
        uint64_t riff = w.size() - 8, data = 800;
        std::memcpy(w.data() + ds, &riff, 8);
        std::memcpy(w.data() + ds + 8, &data, 8);
        auto p = parseRiff(w);
        CHECK(p.a.formatDetail == "RF64 WAVE");
        REQUIRE(p.a.streams.size() == 1);
        CHECK(p.a.streams[0].codec == "pcm_f32le");
        CHECK(p.a.streams[0].sampleCount == 100u);
        CHECK_FALSE(hasDiag(p.a, "riff-size-mismatch"));
        CHECK_FALSE(hasDiag(p.a, "data-past-eof"));
    }
    SECTION("LIST INFO tags and bext") {
        auto w = makeWave(4);
        std::vector<uint8_t> extra;
        putId(extra, "LIST");
        put32(extra, 4 + 8 + 6);
        putId(extra, "INFO");
        putId(extra, "INAM");
        put32(extra, 5);
        extra.insert(extra.end(), {'T', 'o', 'n', 'e', 0, 0});
        std::vector<uint8_t> bext;
        putId(bext, "bext");
        put32(bext, 602);
        size_t b = bext.size();
        bext.resize(bext.size() + 602, 0);
        std::memcpy(bext.data() + b, "A description", 13);
        std::memcpy(bext.data() + b + 256, "Strata", 6);
        bext[b + 338] = 0x10;  // timeReference low byte = 16
        w.insert(w.begin() + 12, bext.begin(), bext.end());
        w.insert(w.end(), extra.begin(), extra.end());
        uint32_t riff = static_cast<uint32_t>(w.size() - 8);
        std::memcpy(w.data() + 4, &riff, 4);
        auto p = parseRiff(w);
        CHECK(p.a.tags["title"] == "Tone");
        CHECK(p.a.tags["bext.originator"] == "Strata");
        CHECK(p.a.formatDetail == "WAVE (Broadcast Wave)");
        auto* bn = p.a.root->findChild("RIFF")->findChild("bext");
        REQUIRE(bn);
        REQUIRE(bn->findField("timeReference"));
        CHECK(std::get<uint64_t>(bn->findField("timeReference")->value) == 16);
    }
}

TEST_CASE("RIFF parser survives every truncation and garbage", "[riff]") {
    for (const char* name : {"pcm16.wav", "surround_extensible.wav", "basic.avi"}) {
        auto d = loadRiff(name);
        REQUIRE_FALSE(d.empty());
        // Every prefix through the headers, then a stride through the payload.
        size_t limit = std::min<size_t>(d.size(), 12288);
        for (size_t n = 0; n <= d.size(); n += (n < limit ? 1 : 1499)) {
            auto p = parseRiff(std::span(d.data(), n));
            REQUIRE(p.a.root);
            size_t budget = 3000;
            expandAll(*p.a.root, budget);
            for (auto& s : p.a.streams)
                for (auto& smp : s.samples) REQUIRE(smp.offset <= n);
        }
    }
    std::mt19937 rng(1234);
    auto base = loadRiff("basic.avi");
    for (int iter = 0; iter < 300; ++iter) {
        std::vector<uint8_t> g(base.begin(), base.begin() + std::min<size_t>(base.size(), 16384));
        if (iter % 3 == 0) {
            for (auto& b : g) b = static_cast<uint8_t>(rng());
            std::memcpy(g.data(), "RIFF", 4);
        } else {
            for (int k = 0; k < 40; ++k) g[rng() % g.size()] = static_cast<uint8_t>(rng());
        }
        auto p = parseRiff(g);
        size_t budget = 3000;
        expandAll(*p.a.root, budget);
        REQUIRE(p.a.root);
    }
}
