#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include "parsers.hpp"
#include "strata/bytesource.hpp"
#include "strata/model.hpp"
#include "strata/pipeline.hpp"

using namespace strata;

namespace {

using Bytes = std::vector<uint8_t>;

Bytes readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

uint32_t crc32(const Bytes& d) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint8_t b : d) {
        crc ^= uint32_t{b} << 24;
        for (int k = 0; k < 8; ++k) crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04C11DB7u : crc << 1;
    }
    return crc;
}

// Long-syntax section with a correct CRC.
Bytes section(uint8_t tid, uint16_t ext, const Bytes& body) {
    Bytes s{tid, 0, 0, static_cast<uint8_t>(ext >> 8), static_cast<uint8_t>(ext), 0xC1, 0, 0};
    s.insert(s.end(), body.begin(), body.end());
    size_t len = s.size() - 3 + 4;
    s[1] = static_cast<uint8_t>(0xB0 | (len >> 8));
    s[2] = static_cast<uint8_t>(len);
    uint32_t c = crc32(s);
    for (int k = 3; k >= 0; --k) s.push_back(static_cast<uint8_t>(c >> (8 * k)));
    return s;
}

struct Pkt {
    uint16_t pid = 0;
    bool pusi = false;
    uint8_t cc = 0;
    Bytes payload;
    bool rai = false;
    int64_t pcr = -1;
};

// Builds one 188-byte packet, stuffing through the adaptation field so the
// payload ends the packet exactly.
Bytes packet(const Pkt& p) {
    Bytes af;
    if (p.rai || p.pcr >= 0 || p.payload.size() < 184) {
        Bytes body;
        uint8_t flags = (p.rai ? 0x40 : 0) | (p.pcr >= 0 ? 0x10 : 0);
        body.push_back(flags);
        if (p.pcr >= 0) {
            uint64_t base = static_cast<uint64_t>(p.pcr) / 300, ext = static_cast<uint64_t>(p.pcr) % 300;
            body.push_back(static_cast<uint8_t>(base >> 25));
            body.push_back(static_cast<uint8_t>(base >> 17));
            body.push_back(static_cast<uint8_t>(base >> 9));
            body.push_back(static_cast<uint8_t>(base >> 1));
            body.push_back(static_cast<uint8_t>(((base & 1) << 7) | 0x7E | (ext >> 8)));
            body.push_back(static_cast<uint8_t>(ext));
        }
        size_t room = 184 - p.payload.size();
        if (room == 1) {
            af = {0};
        } else {
            while (body.size() + 1 < room) body.push_back(0xFF);
            af.push_back(static_cast<uint8_t>(body.size()));
            af.insert(af.end(), body.begin(), body.end());
        }
    }
    uint8_t afc = (af.empty() ? 0 : 2) | (p.payload.empty() ? 0 : 1);
    Bytes b{0x47, static_cast<uint8_t>((p.pusi ? 0x40 : 0) | (p.pid >> 8)), static_cast<uint8_t>(p.pid),
            static_cast<uint8_t>((afc << 4) | (p.cc & 0x0F))};
    b.insert(b.end(), af.begin(), af.end());
    b.insert(b.end(), p.payload.begin(), p.payload.end());
    b.resize(188, 0xFF);
    return b;
}

Bytes psiPayload(const Bytes& sec) {
    Bytes pl{0};
    pl.insert(pl.end(), sec.begin(), sec.end());
    pl.resize(184, 0xFF);
    return pl;
}

Bytes pes(uint8_t sid, int64_t pts, size_t dataLen) {
    Bytes p{0, 0, 1, sid, 0, 0, 0x80, 0x80, 5};
    p.push_back(static_cast<uint8_t>(0x21 | ((pts >> 29) & 0x0E)));
    p.push_back(static_cast<uint8_t>(pts >> 22));
    p.push_back(static_cast<uint8_t>(0x01 | ((pts >> 14) & 0xFE)));
    p.push_back(static_cast<uint8_t>(pts >> 7));
    p.push_back(static_cast<uint8_t>(0x01 | ((pts << 1) & 0xFE)));
    p.resize(p.size() + dataLen, 0xAB);
    return p;
}

// A small single-program stream: PAT, PMT (h264 on 0x100, mp2 on 0x101 with
// an ISO 639 "eng" visual-impaired-commentary descriptor, and 0x102 which
// never appears), then `frames` video PES packets 40 ms apart.
Bytes buildStream(int frames, int ccSkipAt = -1) {
    Bytes out;
    auto add = [&](const Bytes& p) { out.insert(out.end(), p.begin(), p.end()); };
    Bytes pat = section(0x00, 1, {0x00, 0x01, 0xE0 | 0x10, 0x00});
    Bytes pmtBody{0xE1, 0x00, 0xF0, 0x00,
                  0x1B, 0xE1, 0x00, 0xF0, 0x00,
                  0x03, 0xE1, 0x01, 0xF0, 0x06, 0x0A, 0x04, 'e', 'n', 'g', 0x03,
                  0x0F, 0xE1, 0x02, 0xF0, 0x00};
    Bytes pmt = section(0x02, 1, pmtBody);
    add(packet({0x0000, true, 0, psiPayload(pat)}));
    add(packet({0x1000, true, 0, psiPayload(pmt)}));
    uint8_t cc = 0;
    for (int i = 0; i < frames; ++i) {
        if (i == ccSkipAt) ++cc;
        int64_t pts = 90000 + i * 3600;
        Pkt p{0x0100, true, cc++, pes(0xE0, pts, 40), i % 5 == 0, (pts - 63000) * 300};
        add(packet(p));
    }
    Pkt a{0x0101, true, 0, pes(0xC0, 90000, 20)};
    add(packet(a));
    return out;
}

Analysis parseBytes(const Bytes& d, std::unique_ptr<ByteSource>& keep, Options opt = {}) {
    keep = ByteSource::fromMemory(d);
    Analysis a;
    makeMpegtsParser()->parse(*keep, a, opt);
    return a;
}

int countDiag(const Analysis& a, std::string_view id) {
    int n = 0;
    for (const auto& d : a.diagnostics)
        if (d.id == id) ++n;
    return n;
}

const Field* field(const Node& n, std::string_view name) { return n.findField(name); }

void expandAll(Node& n, int depth = 0) {
    n.ensureExpanded();
    if (depth > 6) return;
    for (auto& c : n.children) expandAll(*c, depth + 1);
}

}  // namespace

TEST_CASE("mpegts probes and parses basic.ts", "[mpegts]") {
    auto s = analyzeFile(STRATA_FIXTURES "/media/basic.ts");
    const Analysis& a = s->analysis;
    CHECK(a.format == "mpegts");
    CHECK(a.formatDetail == "MPEG-TS");
    REQUIRE(a.root);
    CHECK(a.root->findChild("PAT"));
    const Node* pmt = a.root->findChild("PMT");
    REQUIRE(pmt);
    REQUIRE(field(*pmt, "CRC_32"));
    CHECK(field(*pmt, "CRC_32")->display.find("ok") != std::string::npos);
    CHECK(a.root->findChild("SDT"));

    REQUIRE(a.streams.size() == 2);
    const Stream& v = a.streams[0];
    CHECK(v.codec == "h264");
    CHECK(v.codecTag == "0x1B");
    CHECK(v.kind == StreamKind::Video);
    CHECK(v.id == 0x100);
    REQUIRE(v.refs.size() == 1);
    CHECK(v.refs[0].type == "program");
    CHECK(v.refs[0].targetId == "1");
    REQUIRE(v.durationSec);
    CHECK(*v.durationSec == Catch::Approx(1.96).margin(0.1));
    CHECK_FALSE(v.samples.empty());
    CHECK(v.samples.front().key);
    const Stream& au = a.streams[1];
    CHECK(au.codec == "aac");
    CHECK(au.kind == StreamKind::Audio);
    REQUIRE(a.containerDurationSec);
    CHECK(*a.containerDurationSec > 1.5);
    CHECK(*a.containerDurationSec < 2.5);
    CHECK(countDiag(a, "ts-continuity-error") == 0);
    CHECK(countDiag(a, "ts-lost-sync") == 0);
    CHECK(countDiag(a, "ts-psi-crc") == 0);
    CHECK(countDiag(a, "ts-truncated-packet") == 0);
}

TEST_CASE("mpegts packets stay lazy behind PID groups", "[mpegts]") {
    auto s = analyzeFile(STRATA_FIXTURES "/media/basic.ts");
    Node& root = *s->analysis.root;
    Node* g = nullptr;
    for (auto& c : root.children)
        if (c->kind == "group" && c->name == "PID 0x0100") g = c.get();
    REQUIRE(g);
    CHECK_FALSE(g->expanded);
    CHECK(g->label.find("video") != std::string::npos);
    CHECK(g->children.empty());
    g->ensureExpanded();
    REQUIRE_FALSE(g->children.empty());
    const Node& first = *g->children.front();
    CHECK(first.kind == "packet");
    CHECK(first.range.size == 188);
    REQUIRE(field(first, "PID"));
    CHECK(std::get<uint64_t>(field(first, "PID")->value) == 0x100);
    const Node* hdr = nullptr;
    for (auto& c : first.children)
        if (c->name == "PES") hdr = c.get();
    REQUIRE(hdr);
    CHECK(field(*hdr, "PTS"));
    uint64_t packets = std::get<uint64_t>(field(*g, "packets")->value);
    CHECK(g->children.size() == packets);

    // PID groups interleave, so resolve within the group: nodeAt drills
    // through the lazy packets down to the PES header.
    Node* at = nodeAt(*g, hdr->range.offset);
    REQUIRE(at);
    CHECK(at->name == "PES");
}

TEST_CASE("mpegts two_programs.ts maps streams to programs", "[mpegts]") {
    auto s = analyzeFile(STRATA_FIXTURES "/media/two_programs.ts");
    const Analysis& a = s->analysis;
    int pmts = 0;
    for (auto& c : a.root->children)
        if (c->name == "PMT") ++pmts;
    CHECK(pmts == 2);
    REQUIRE(a.streams.size() == 3);
    CHECK(a.streams[0].refs[0].targetId == "1");
    CHECK(a.streams[1].refs[0].targetId == "1");
    CHECK(a.streams[2].refs[0].targetId == "2");
    CHECK(a.streams[2].codec == "h264");
    CHECK(countDiag(a, "ts-pid-absent") == 0);
    CHECK(countDiag(a, "ts-continuity-error") == 0);
}

TEST_CASE("mpegts hand-built stream decodes descriptors and flags absent PIDs", "[mpegts]") {
    std::unique_ptr<ByteSource> src;
    Bytes d = buildStream(10);
    CHECK(makeMpegtsParser()->probe(*ByteSource::fromMemory(d)) >= 90);
    Analysis a = parseBytes(d, src);
    REQUIRE(a.streams.size() == 3);
    CHECK(a.streams[1].codec == "mp2");
    CHECK(a.streams[1].language == "eng");
    CHECK(a.streams[1].visualImpaired);
    CHECK(a.streams[0].sampleCount == 10);
    REQUIRE(a.streams[0].samples.size() == 10);
    CHECK(a.streams[0].samples[0].key);
    CHECK_FALSE(a.streams[0].samples[1].key);
    CHECK(a.streams[0].samples[1].pts - a.streams[0].samples[0].pts == 3600);
    REQUIRE(a.streams[0].durationSec);
    CHECK(*a.streams[0].durationSec == Catch::Approx(0.36));
    REQUIRE(a.containerDurationSec);
    CHECK(*a.containerDurationSec == Catch::Approx(0.36));
    CHECK(countDiag(a, "ts-pid-absent") == 1);
    CHECK(countDiag(a, "ts-continuity-error") == 0);

    Options noIndex;
    noIndex.frameIndex = false;
    Analysis b = parseBytes(d, src, noIndex);
    CHECK(b.streams[0].samples.empty());
    CHECK(b.streams[0].sampleCount == 10);
}

TEST_CASE("mpegts reports continuity counter errors", "[mpegts]") {
    std::unique_ptr<ByteSource> src;
    Analysis a = parseBytes(buildStream(10, 4), src);
    REQUIRE(countDiag(a, "ts-continuity-error") == 1);
    for (const auto& d : a.diagnostics)
        if (d.id == "ts-continuity-error") {
            CHECK(d.stream == 0);
            REQUIRE(d.range);
            CHECK(d.range->offset == (2 + 4) * 188);
        }
}

TEST_CASE("mpegts resyncs over garbage between packets", "[mpegts]") {
    Bytes d = buildStream(10);
    Bytes junk(77, 0x00);
    d.insert(d.begin() + 5 * 188, junk.begin(), junk.end());
    std::unique_ptr<ByteSource> src;
    Analysis a = parseBytes(d, src);
    CHECK(countDiag(a, "ts-lost-sync") == 1);
    CHECK(std::get<uint64_t>(field(*a.root, "packets")->value) == 13);
    CHECK(a.streams[0].sampleCount == 10);
    CHECK(countDiag(a, "ts-continuity-error") == 0);
    // Packets after the garbage are still reachable through the lazy group.
    expandAll(*a.root);
}

TEST_CASE("mpegts reports PSI CRC failures", "[mpegts]") {
    Bytes d = buildStream(3);
    d[188 + 5 + 14] ^= 0xFF;  // inside the PMT body
    std::unique_ptr<ByteSource> src;
    Analysis a = parseBytes(d, src);
    CHECK(countDiag(a, "ts-psi-crc") == 1);
    CHECK(a.streams.empty());
}

TEST_CASE("mpegts handles M2TS and 204-byte layouts", "[mpegts]") {
    Bytes ts = buildStream(6);
    Bytes m2ts, rs;
    for (size_t i = 0; i < ts.size(); i += 188) {
        uint32_t ats = static_cast<uint32_t>(i * 10);
        for (int k = 3; k >= 0; --k) m2ts.push_back(static_cast<uint8_t>(ats >> (8 * k)));
        m2ts.insert(m2ts.end(), ts.begin() + static_cast<long>(i), ts.begin() + static_cast<long>(i + 188));
        rs.insert(rs.end(), ts.begin() + static_cast<long>(i), ts.begin() + static_cast<long>(i + 188));
        rs.insert(rs.end(), 16, 0x00);
    }
    std::unique_ptr<ByteSource> s1, s2;
    Analysis a = parseBytes(m2ts, s1);
    CHECK(a.formatDetail == "M2TS");
    CHECK(a.streams.size() == 3);
    CHECK(countDiag(a, "ts-lost-sync") == 0);
    expandAll(*a.root);
    Analysis b = parseBytes(rs, s2);
    CHECK(b.formatDetail.starts_with("MPEG-TS"));
    CHECK(b.streams.size() == 3);
    CHECK(countDiag(b, "ts-lost-sync") == 0);
}

TEST_CASE("mpegts survives every prefix truncation", "[mpegts]") {
    Bytes full = readFile(STRATA_FIXTURES "/media/basic.ts");
    REQUIRE(full.size() > 188 * 10);
    for (size_t n = 0; n <= full.size(); ++n) {
        Bytes cut(full.begin(), full.begin() + static_cast<long>(n));
        auto src = ByteSource::fromMemory(cut);
        Analysis a;
        makeMpegtsParser()->parse(*src, a, {});
        REQUIRE(a.root);
        if (n % 188 != 0) {
            REQUIRE(countDiag(a, "ts-truncated-packet") == 1);
        }
        if (n % 997 == 0) expandAll(*a.root);
    }
}
