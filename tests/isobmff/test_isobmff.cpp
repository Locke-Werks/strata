#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <random>
#include <vector>

#include "parsers.hpp"
#include "strata/bytesource.hpp"
#include "strata/model.hpp"

using namespace strata;
using Catch::Matchers::WithinAbs;

namespace {

struct Parsed {
    std::vector<uint8_t> bytes;
    std::unique_ptr<ByteSource> src;
    Analysis a;
};

std::vector<uint8_t> readFile(const char* name) {
    std::ifstream f(std::string(STRATA_FIXTURES "/media/") + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

std::unique_ptr<Parsed> parseBytes(std::vector<uint8_t> bytes, Options opt = {}) {
    auto p = std::make_unique<Parsed>();
    p->bytes = std::move(bytes);
    p->src = ByteSource::fromMemory(p->bytes);
    makeIsobmffParser()->parse(*p->src, p->a, opt);
    return p;
}

std::unique_ptr<Parsed> parseFixture(const char* name, Options opt = {}) {
    auto b = readFile(name);
    REQUIRE(!b.empty());
    return parseBytes(std::move(b), opt);
}

const Node* find(const Node& n, std::string_view name) {
    if (n.name == name) return &n;
    for (auto& c : n.children)
        if (auto* r = find(*c, name)) return r;
    return nullptr;
}

const Stream* streamOf(const Analysis& a, StreamKind k) {
    for (auto& s : a.streams)
        if (s.kind == k) return &s;
    return nullptr;
}

bool hasDiag(const Analysis& a, std::string_view id) {
    for (auto& d : a.diagnostics)
        if (d.id == id) return true;
    return false;
}

void checkRanges(const Node& n, uint64_t fileSize) {
    CHECK(n.range.end() <= fileSize);
    CHECK(n.headerSize <= n.range.size);
    for (auto& c : n.children) {
        CHECK(c->range.offset >= n.range.offset);
        CHECK(c->range.end() <= n.range.end());
        CHECK(c->parent == &n);
        checkRanges(*c, fileSize);
    }
}

void dump(const Node& n, int d = 0) {
    std::printf("%*s%s [%llu+%llu]%s\n", d * 2, "", n.name.c_str(), (unsigned long long)n.range.offset,
                (unsigned long long)n.range.size, n.truncated ? " TRUNC" : "");
    for (auto& f : n.fields) std::printf("%*s  . %s = %s\n", d * 2, "", f.name.c_str(), f.display.c_str());
    for (auto& c : n.children) dump(*c, d + 1);
}

}  // namespace

TEST_CASE("isobmff dump fixture", "[.dump]") {
    for (auto* f : {"timecode.mov", "fragmented.mp4"}) {
        auto p = parseFixture(f);
        dump(*p->a.root);
        for (auto& s : p->a.streams)
            std::printf("stream %d id %llu %s %s %s lang=%s name=%s n=%zu fr=%g\n", s.index,
                        (unsigned long long)s.id, toString(s.kind), s.codec.c_str(), s.codecTag.c_str(),
                        s.language.c_str(), s.name.c_str(), s.samples.size(), s.frameRate.value_or(0));
        for (auto& d : p->a.diagnostics) std::printf("diag %s: %s\n", d.id.c_str(), d.title.c_str());
    }
}

TEST_CASE("isobmff probe", "[isobmff]") {
    auto parser = makeIsobmffParser();
    auto mp4 = readFile("faststart.mp4");
    auto src = ByteSource::fromMemory(mp4);
    CHECK(parser->probe(*src) == 100);

    // QuickTime with no ftyp: moov first.
    std::vector<uint8_t> qt = {0, 0, 0, 8, 'm', 'o', 'o', 'v'};
    auto qs = ByteSource::fromMemory(qt);
    CHECK(parser->probe(*qs) > 50);

    std::vector<uint8_t> wav = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E'};
    auto ws = ByteSource::fromMemory(wav);
    CHECK(parser->probe(*ws) == 0);
}

TEST_CASE("isobmff faststart.mp4", "[isobmff]") {
    auto p = parseFixture("faststart.mp4");
    auto& a = p->a;
    checkRanges(*a.root, p->bytes.size());
    REQUIRE(a.root->children.size() >= 3);
    CHECK(a.root->children[0]->name == "ftyp");
    CHECK(a.formatDetail.starts_with("MP4"));
    CHECK(a.formatDetail.find("isom") != std::string::npos);
    // faststart puts moov before mdat
    size_t moovI = 99, mdatI = 99;
    for (size_t i = 0; i < a.root->children.size(); ++i) {
        if (a.root->children[i]->name == "moov") moovI = i;
        if (a.root->children[i]->name == "mdat") mdatI = i;
    }
    CHECK(moovI < mdatI);
    CHECK(a.diagnostics.empty());
    REQUIRE(a.containerDurationSec);
    CHECK(*a.containerDurationSec > 0.5);

    const Stream* v = streamOf(a, StreamKind::Video);
    const Stream* au = streamOf(a, StreamKind::Audio);
    REQUIRE(v);
    REQUIRE(au);
    CHECK(v->codec == "h264");
    CHECK(v->codecTag == "avc1");
    CHECK(v->width.value_or(0) > 0);
    CHECK(v->height.value_or(0) > 0);
    REQUIRE(v->codecConfig);
    CHECK(p->bytes[v->codecConfig->offset] == 1);  // avcC configurationVersion
    CHECK((v->node && v->node->name == "trak"));
    CHECK(v->id >= 1);
    CHECK(v->timescale > 0);
    REQUIRE_FALSE(v->samples.empty());
    CHECK(v->samples[0].key);
    CHECK(v->sampleCount.value_or(0) == v->samples.size());
    CHECK(v->frameRate.has_value());
    for (auto& sm : v->samples) CHECK(sm.offset + sm.size <= p->bytes.size());
    CHECK(au->codec == "aac");
    CHECK(au->sampleRate.value_or(0) > 0);
    CHECK(au->channels.value_or(0) >= 1);
    CHECK(au->codecConfig.has_value());

    const Node* avcC = find(*a.root, "avcC");
    REQUIRE(avcC);
    CHECK(avcC->findField("AVCProfileIndication"));
    CHECK(avcC->findField("SPS[0]"));
    const Node* esds = find(*a.root, "esds");
    REQUIRE(esds);
    CHECK(esds->findField("audioObjectType"));
    const Node* mvhd = find(*a.root, "mvhd");
    REQUIRE(mvhd);
    auto* ts = mvhd->findField("timescale");
    REQUIRE(ts);
    REQUIRE(ts->range);
    CHECK(ts->range->size == 4);
    // mdat payload stays unparsed
    CHECK(find(*a.root, "mdat")->children.empty());
}

TEST_CASE("isobmff moov_at_end.mp4", "[isobmff]") {
    auto p = parseFixture("moov_at_end.mp4");
    auto& a = p->a;
    checkRanges(*a.root, p->bytes.size());
    CHECK(a.root->children.back()->name == "moov");
    CHECK(a.streams.size() == 2);
    CHECK(a.diagnostics.empty());
    auto* v = streamOf(a, StreamKind::Video);
    REQUIRE(v);
    CHECK_FALSE(v->samples.empty());
}

TEST_CASE("isobmff hevc.mp4", "[isobmff]") {
    auto p = parseFixture("hevc.mp4");
    auto& a = p->a;
    REQUIRE(a.streams.size() == 1);
    auto& v = a.streams[0];
    CHECK(v.codec == "hevc");
    CHECK(v.codecTag == "hvc1");
    REQUIRE(v.codecConfig);
    const Node* hvcC = find(*a.root, "hvcC");
    REQUIRE(hvcC);
    CHECK(hvcC->findField("general_profile_idc"));
    CHECK(hvcC->findField("VPS[0]"));
    CHECK(hvcC->findField("SPS[0]"));
    CHECK(hvcC->findField("PPS[0]"));
}

TEST_CASE("isobmff timecode.mov", "[isobmff]") {
    auto p = parseFixture("timecode.mov");
    auto& a = p->a;
    checkRanges(*a.root, p->bytes.size());
    CHECK(a.formatDetail.starts_with("QuickTime"));
    const Stream* tc = streamOf(a, StreamKind::Timecode);
    REQUIRE(tc);
    CHECK(tc->codec == "timecode");
    CHECK(tc->codecTag == "tmcd");
    const Stream* v = streamOf(a, StreamKind::Video);
    REQUIRE(v);
    bool refd = false;
    for (auto& r : v->refs)
        if (r.type == "tmcd" && r.target == tc->index) refd = true;
    CHECK(refd);
    const Node* tref = find(*a.root, "tref");
    REQUIRE(tref);
    REQUIRE_FALSE(tref->children.empty());
    CHECK(tref->children[0]->findField("track_IDs[0]"));
    // timecode sample entry fields
    const Node* trak = tc->node;
    REQUIRE(trak);
    const Node* entry = find(*trak, "stsd");
    REQUIRE(entry);
    REQUIRE_FALSE(entry->children.empty());
    CHECK(entry->children[0]->findField("frame_duration"));
    CHECK(entry->children[0]->findField("number_of_frames"));
    CHECK(a.diagnostics.empty());
}

TEST_CASE("isobmff fragmented.mp4", "[isobmff]") {
    auto p = parseFixture("fragmented.mp4");
    auto& a = p->a;
    checkRanges(*a.root, p->bytes.size());
    CHECK(a.formatDetail.find("fragmented") != std::string::npos);
    CHECK(find(*a.root, "moof"));
    CHECK(find(*a.root, "trun"));
    CHECK(find(*a.root, "tfhd"));
    CHECK(find(*a.root, "trex"));
    CHECK(find(*a.root, "tfdt"));
    auto* v = streamOf(a, StreamKind::Video);
    auto* au = streamOf(a, StreamKind::Audio);
    REQUIRE(v);
    REQUIRE(au);
    REQUIRE(v->samples.size() > 10);
    CHECK(v->samples[0].key);
    for (auto& sm : v->samples) CHECK(sm.offset + sm.size <= p->bytes.size());
    // samples land inside an mdat
    for (auto& sm : v->samples) {
        bool inside = false;
        for (auto& c : a.root->children)
            if (c->name == "mdat" && sm.offset >= c->range.offset + c->headerSize && sm.offset + sm.size <= c->range.end())
                inside = true;
        CHECK(inside);
    }
    REQUIRE(v->durationSec);
    CHECK(*v->durationSec > 0.5);
    REQUIRE(a.containerDurationSec);
    CHECK(a.diagnostics.empty());
    // the same file without a frame index still counts samples
    Options o;
    o.frameIndex = false;
    auto q = parseFixture("fragmented.mp4", o);
    auto* qv = streamOf(q->a, StreamKind::Video);
    REQUIRE(qv);
    CHECK(qv->samples.empty());
    CHECK(qv->sampleCount.value_or(0) == v->samples.size());
}

TEST_CASE("isobmff vfr.mp4", "[isobmff]") {
    auto p = parseFixture("vfr.mp4");
    auto* v = streamOf(p->a, StreamKind::Video);
    REQUIRE(v);
    REQUIRE(v->samples.size() > 20);
    CHECK_FALSE(v->frameRate.has_value());
    auto fast = parseFixture("faststart.mp4");
    auto* cfr = streamOf(fast->a, StreamKind::Video);
    REQUIRE(cfr);
    REQUIRE(cfr->frameRate);
}

TEST_CASE("isobmff truncated.mp4", "[isobmff]") {
    auto p = parseFixture("truncated.mp4");
    auto& a = p->a;
    checkRanges(*a.root, p->bytes.size());
    CHECK(hasDiag(a, "box-truncated"));
    CHECK(hasDiag(a, "chunk-offset-beyond-eof"));
    const Node* mdat = find(*a.root, "mdat");
    REQUIRE(mdat);
    CHECK(mdat->truncated);
    CHECK(mdat->findField("declared_size"));
    CHECK(a.streams.size() == 2);
}

TEST_CASE("isobmff size encodings", "[isobmff]") {
    // ftyp, a largesize free box, a uuid box, then size-0 mdat to EOF.
    std::vector<uint8_t> b = {0, 0, 0, 16, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0, 0, 2, 0};
    std::vector<uint8_t> big = {0, 0, 0, 1, 'f', 'r', 'e', 'e', 0, 0, 0, 0, 0, 0, 0, 20, 1, 2, 3, 4};
    b.insert(b.end(), big.begin(), big.end());
    std::vector<uint8_t> uuid = {0, 0, 0, 26, 'u', 'u', 'i', 'd'};
    for (int i = 0; i < 16; ++i) uuid.push_back(uint8_t(i));
    uuid.push_back(0xaa);
    uuid.push_back(0xbb);
    b.insert(b.end(), uuid.begin(), uuid.end());
    std::vector<uint8_t> md = {0, 0, 0, 0, 'm', 'd', 'a', 't', 9, 9, 9, 9, 9};
    b.insert(b.end(), md.begin(), md.end());
    auto p = parseBytes(b);
    auto& r = *p->a.root;
    REQUIRE(r.children.size() == 4);
    CHECK(r.children[1]->name == "free");
    CHECK(r.children[1]->headerSize == 16);
    CHECK(r.children[1]->range.size == 20);
    CHECK(r.children[2]->name == "uuid");
    CHECK(r.children[2]->headerSize == 24);
    CHECK(r.children[2]->findField("usertype"));
    CHECK(r.children[3]->name == "mdat");
    CHECK(r.children[3]->range.end() == b.size());
    CHECK(hasDiag(p->a, "moov-missing"));
    CHECK_FALSE(hasDiag(p->a, "box-truncated"));

    // impossible size
    std::vector<uint8_t> bad = {0, 0, 0, 16, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0, 0, 2, 0,
                                0, 0, 0, 3, 'm', 'o', 'o', 'v', 0, 0, 0, 0};
    auto q = parseBytes(bad);
    CHECK(hasDiag(q->a, "box-size-invalid"));
}

TEST_CASE("isobmff lazy containers", "[isobmff]") {
    Options o;
    o.lazyThreshold = 64;
    auto p = parseFixture("faststart.mp4", o);
    Node* moov = nullptr;
    for (auto& c : p->a.root->children)
        if (c->name == "moov") moov = c.get();
    REQUIRE(moov);
    // streams were still built (the builder expands on demand)
    CHECK(p->a.streams.size() == 2);
    moov->ensureExpanded();
    CHECK(moov->findChild("trak"));
    CHECK(moov->findChild("mvhd"));
}

TEST_CASE("isobmff never crashes on garbage", "[isobmff]") {
    auto parser = makeIsobmffParser();
    std::mt19937 rng(1234);
    for (int iter = 0; iter < 300; ++iter) {
        std::vector<uint8_t> b(size_t(rng() % 512));
        for (auto& x : b) x = uint8_t(rng());
        // seed some plausible headers so the walk gets deep
        if (b.size() >= 8) {
            static const char* kTypes[] = {"moov", "trak", "stsd", "moof", "traf", "trun", "meta", "ilst"};
            const char* t = kTypes[rng() % 8];
            b[0] = 0; b[1] = 0;
            std::copy(t, t + 4, b.begin() + 4);
        }
        auto src = ByteSource::fromMemory(b);
        Analysis a;
        (void)parser->probe(*src);
        parser->parse(*src, a, {});
        REQUIRE(a.root);
        checkRanges(*a.root, b.size());
    }
}

TEST_CASE("isobmff every prefix of a small file", "[isobmff]") {
    auto full = readFile("hevc.mp4");
    REQUIRE(full.size() < 20000);
    auto parser = makeIsobmffParser();
    for (size_t n = 0; n <= full.size(); ++n) {
        std::vector<uint8_t> b(full.begin(), full.begin() + std::ptrdiff_t(n));
        auto src = ByteSource::fromMemory(b);
        Analysis a;
        parser->parse(*src, a, {});
        REQUIRE(a.root);
        for (auto& s : a.streams)
            for (auto& sm : s.samples) (void)sm;
        if (n < full.size() && n > 32) REQUIRE_FALSE(a.diagnostics.empty());
    }
}

TEST_CASE("isobmff mutated real file", "[isobmff]") {
    auto full = readFile("timecode.mov");
    auto parser = makeIsobmffParser();
    std::mt19937 rng(99);
    for (int iter = 0; iter < 400; ++iter) {
        auto b = full;
        for (int k = 0; k < 8; ++k) b[rng() % b.size()] = uint8_t(rng());
        auto src = ByteSource::fromMemory(b);
        Analysis a;
        parser->parse(*src, a, {});
        REQUIRE(a.root);
    }
}
