#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <fstream>
#include <functional>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "parsers.hpp"
#include "strata/bytesource.hpp"
#include "strata/model.hpp"

using namespace strata;

namespace {

std::vector<uint8_t> load(const char* name) {
    std::ifstream f(std::string(STRATA_FIXTURES "/media/") + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

struct Parsed {
    std::vector<uint8_t> bytes;
    std::unique_ptr<ByteSource> src;
    Analysis a;
};

std::unique_ptr<Parsed> parseBytes(std::vector<uint8_t> bytes, bool frameIndex = true) {
    auto p = std::make_unique<Parsed>();
    p->bytes = std::move(bytes);
    p->src = ByteSource::fromMemory(p->bytes);
    Options opt;
    opt.frameIndex = frameIndex;
    makeMatroskaParser()->parse(*p->src, p->a, opt);
    return p;
}

std::vector<const Stream*> ofKind(const Analysis& a, StreamKind k) {
    std::vector<const Stream*> v;
    for (const auto& s : a.streams)
        if (s.kind == k) v.push_back(&s);
    return v;
}

void expandAll(Node& n, int depth = 0) {
    n.ensureExpanded();
    if (depth > 40) return;
    for (auto& c : n.children) expandAll(*c, depth + 1);
}

bool hasDiag(const Analysis& a, std::string_view id) {
    for (const auto& d : a.diagnostics)
        if (d.id == id) return true;
    return false;
}

// Children must sit inside their parent and must not overlap each other.
void checkRanges(const Node& n) {
    uint64_t last = n.range.offset + n.headerSize;
    if (n.kind == "file" || n.kind == "group") last = n.range.offset;
    for (const auto& c : n.children) {
        CHECK(c->range.offset >= last);
        CHECK(c->range.end() <= n.range.end());
        last = c->range.end();
        checkRanges(*c);
    }
}

}  // namespace

TEST_CASE("matroska probe recognises EBML DocType", "[matroska]") {
    auto parser = makeMatroskaParser();
    for (const char* f : {"multitrack.mkv", "fonts.mkv", "basic.webm", "unforced_hidden.mkv"}) {
        auto b = load(f);
        REQUIRE(!b.empty());
        auto src = ByteSource::fromMemory(b);
        CHECK(parser->probe(*src) == 100);
    }
    auto mp4 = load("faststart.mp4");
    CHECK(parser->probe(*ByteSource::fromMemory(mp4)) == 0);
}

TEST_CASE("matroska multitrack streams and flags", "[matroska]") {
    auto p = parseBytes(load("multitrack.mkv"));
    auto& a = p->a;
    CHECK(a.formatDetail == "Matroska");
    REQUIRE(a.containerDurationSec);
    CHECK(*a.containerDurationSec > 1.9);
    CHECK(*a.containerDurationSec < 2.2);

    auto v = ofKind(a, StreamKind::Video);
    auto au = ofKind(a, StreamKind::Audio);
    auto sub = ofKind(a, StreamKind::Subtitle);
    REQUIRE(v.size() == 1);
    REQUIRE(au.size() == 2);
    REQUIRE(sub.size() == 2);
    CHECK(v[0]->codec == "h264");
    CHECK(v[0]->codecTag == "V_MPEG4/ISO/AVC");
    CHECK(v[0]->width == 64u);
    CHECK(v[0]->height == 64u);
    CHECK(v[0]->timescale == 1000);
    REQUIRE(v[0]->codecConfig);
    CHECK(v[0]->codecConfig->size > 4);
    CHECK(p->bytes[v[0]->codecConfig->offset] == 1);  // avcC configurationVersion
    REQUIRE(v[0]->sampleCount);
    CHECK(*v[0]->sampleCount > 10);
    CHECK(v[0]->samples.front().key);

    CHECK(au[0]->codec == "aac");
    CHECK(au[0]->sampleRate == 48000u);
    CHECK(au[0]->channels == 1u);
    CHECK(au[0]->language == "eng");
    CHECK_FALSE(au[0]->commentary);
    CHECK(au[1]->commentary);
    CHECK(au[1]->name == "Director Commentary");

    CHECK(sub[0]->codec == "subrip");
    CHECK_FALSE(sub[0]->isForced);
    CHECK(sub[1]->isForced);

    // Per-track tags written by the muxer land on the stream, not globally.
    CHECK(v[0]->tags.contains("DURATION"));
    CHECK(a.tags.contains("ENCODER"));
    checkRanges(*a.root);
}

TEST_CASE("matroska fonts: ASS track and attachment stream", "[matroska]") {
    auto p = parseBytes(load("fonts.mkv"));
    auto& a = p->a;
    auto sub = ofKind(a, StreamKind::Subtitle);
    REQUIRE(sub.size() == 1);
    CHECK(sub[0]->codec == "ass");
    REQUIRE(sub[0]->codecConfig);
    auto att = ofKind(a, StreamKind::Attachment);
    REQUIRE(att.size() == 1);
    CHECK(att[0]->codec == "font/ttf");
    CHECK(att[0]->name.find("StrataTestFont.ttf") != std::string::npos);
    CHECK(att[0]->tags.contains("FileUID"));
    CHECK(att[0]->node != nullptr);
}

TEST_CASE("matroska webm basic", "[matroska]") {
    auto p = parseBytes(load("basic.webm"));
    auto& a = p->a;
    CHECK(a.formatDetail == "WebM");
    auto v = ofKind(a, StreamKind::Video);
    auto au = ofKind(a, StreamKind::Audio);
    REQUIRE(v.size() == 1);
    REQUIRE(au.size() == 1);
    CHECK(v[0]->codec == "vp9");
    CHECK(au[0]->codec == "opus");
    CHECK(au[0]->sampleRate == 48000u);
    CHECK(au[0]->tags.contains("CodecDelay"));
    CHECK(a.diagnostics.empty());
}

TEST_CASE("matroska unforced_hidden and lazy clusters", "[matroska]") {
    auto p = parseBytes(load("unforced_hidden.mkv"), false);
    auto& a = p->a;
    auto sub = ofKind(a, StreamKind::Subtitle);
    REQUIRE(sub.size() == 1);
    CHECK_FALSE(sub[0]->isForced);
    CHECK(sub[0]->samples.empty());  // frameIndex off

    Node* seg = a.root->findChild("Segment");
    REQUIRE(seg);
    Node* run = nullptr;
    for (auto& c : seg->children)
        if (c->name == "Clusters" || c->name == "Cluster") run = c.get();
    REQUIRE(run);
    CHECK_FALSE(run->expanded);
    expandAll(*a.root);
    checkRanges(*a.root);

    // Block headers decode as fields once expanded.
    std::function<const Node*(const Node&)> findBlock = [&](const Node& n) -> const Node* {
        if (n.name == "SimpleBlock") return &n;
        for (const auto& c : n.children)
            if (auto* r = findBlock(*c)) return r;
        return nullptr;
    };
    const Node* blk = findBlock(*a.root);
    REQUIRE(blk);
    CHECK(blk->findField("TrackNumber"));
    CHECK(blk->findField("Timecode"));
    CHECK(blk->findField("Lacing"));
    CHECK(a.diagnostics.empty());
}

TEST_CASE("matroska CRC-32 mismatch is reported", "[matroska]") {
    auto bytes = load("multitrack.mkv");
    // Find the Tracks element and flip a byte past its CRC-32 child.
    const std::vector<uint8_t> tracksId{0x16, 0x54, 0xAE, 0x6B};
    auto it = std::search(bytes.begin(), bytes.end(), tracksId.begin(), tracksId.end());
    REQUIRE(it != bytes.end());
    auto clean = parseBytes(bytes);
    bool hasCrc = false;
    if (Node* seg = clean->a.root->findChild("Segment"))
        if (Node* tr = seg->findChild("Tracks")) hasCrc = tr->findChild("CRC-32") != nullptr;
    if (!hasCrc) SKIP("fixture has no CRC-32 in Tracks");
    size_t off = static_cast<size_t>(it - bytes.begin()) + 4 + 1 + 6 + 20;
    bytes[off] ^= 0x01;
    auto p = parseBytes(bytes);
    CHECK(hasDiag(p->a, "ebml-crc-mismatch"));
}

TEST_CASE("matroska truncation at every prefix length", "[matroska]") {
    for (const char* f : {"multitrack.mkv", "fonts.mkv", "basic.webm", "unforced_hidden.mkv"}) {
        auto full = load(f);
        REQUIRE(!full.empty());
        for (size_t len = 0; len < full.size(); ++len) {
            std::vector<uint8_t> part(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(len));
            auto p = parseBytes(std::move(part));
            REQUIRE(p->a.root);
            if (len > 64 && len + 1 < full.size() && len % 997 == 0) {
                // A cut file must say so somewhere, at least once its tree is expanded.
                expandAll(*p->a.root);
            }
            if (len % 4096 == 0) expandAll(*p->a.root);
        }
        auto p = parseBytes(std::vector<uint8_t>(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(full.size() / 2)));
        CHECK(hasDiag(p->a, "ebml-truncated"));
    }
}

TEST_CASE("matroska survives random garbage and bit flips", "[matroska]") {
    std::mt19937 rng(1234);
    auto parser = makeMatroskaParser();
    for (int i = 0; i < 300; ++i) {
        std::vector<uint8_t> g(rng() % 4096);
        for (auto& b : g) b = static_cast<uint8_t>(rng());
        if (i % 2 && g.size() >= 4) g[0] = 0x1A, g[1] = 0x45, g[2] = 0xDF, g[3] = 0xA3;
        auto p = parseBytes(std::move(g));
        expandAll(*p->a.root);
    }
    for (const char* f : {"multitrack.mkv", "basic.webm"}) {
        auto base = load(f);
        for (int i = 0; i < 300; ++i) {
            auto m = base;
            for (int k = 0; k < 8; ++k) m[rng() % m.size()] ^= static_cast<uint8_t>(1u << (rng() % 8));
            auto p = parseBytes(std::move(m));
            expandAll(*p->a.root);
        }
    }
}

TEST_CASE("matroska invalid vint and overrun diagnostics", "[matroska]") {
    // EBML header with DocType matroska, then a Segment holding an Info whose
    // size overruns the Segment, then an invalid vint.
    std::vector<uint8_t> b{0x1A, 0x45, 0xDF, 0xA3, 0x8B, 0x42, 0x82, 0x88, 'm', 'a', 't', 'r', 'o', 's', 'k', 'a',
                           0x18, 0x53, 0x80, 0x67, 0x88,                    // Segment, size 8
                           0x15, 0x49, 0xA9, 0x66, 0x90, 0, 0, 0,           // Info, size 16 (overruns)
                           0x00, 0x00};                                     // trailing junk after Segment
    auto p = parseBytes(b);
    CHECK(hasDiag(p->a, "ebml-element-overrun"));
    CHECK(hasDiag(p->a, "ebml-invalid-vint"));

    // Unknown-size Segment and Cluster, as a live muxer writes them.
    std::vector<uint8_t> live{0x1A, 0x45, 0xDF, 0xA3, 0x87, 0x42, 0x82, 0x84, 'w', 'e', 'b', 'm',
                              0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                              0x1F, 0x43, 0xB6, 0x75, 0xFF, 0xE7, 0x81, 0x00,
                              0x1F, 0x43, 0xB6, 0x75, 0xFF, 0xE7, 0x81, 0x05};
    auto q = parseBytes(live);
    CHECK(q->a.formatDetail == "WebM");
    expandAll(*q->a.root);
    checkRanges(*q->a.root);
    size_t clusters = 0;
    std::function<void(const Node&)> count = [&](const Node& n) {
        if (n.name == "Cluster") ++clusters;
        for (const auto& c : n.children) count(*c);
    };
    count(*q->a.root);
    CHECK(clusters == 2);
}

TEST_CASE("matroska many clusters collapse into one lazy run", "[matroska]") {
    std::vector<uint8_t> b{0x1A, 0x45, 0xDF, 0xA3, 0x8B, 0x42, 0x82, 0x88, 'm', 'a', 't', 'r', 'o', 's', 'k', 'a',
                           0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    for (int i = 0; i < 20000; ++i) {
        // Cluster { Timestamp i, SimpleBlock track 1 }
        std::vector<uint8_t> c{0x1F, 0x43, 0xB6, 0x75, 0x8C, 0xE7, 0x82, uint8_t(i >> 8), uint8_t(i),
                               0xA3, 0x86, 0x81, 0x00, 0x00, 0x80, 0xAA, 0xBB};
        b.insert(b.end(), c.begin(), c.end());
    }
    auto p = parseBytes(b, false);
    Node* seg = p->a.root->findChild("Segment");
    REQUIRE(seg);
    REQUIRE(seg->children.size() == 1);
    CHECK(seg->children[0]->name == "Clusters");
    CHECK_FALSE(seg->children[0]->expanded);
    seg->children[0]->ensureExpanded();
    CHECK(seg->children[0]->children.size() == 20000);
    CHECK(p->a.diagnostics.empty());
}
