#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "../../diag/diag_rules.hpp"
#include "strata/pipeline.hpp"

using namespace strata;

namespace {

Node& root(Analysis& a, uint64_t size) {
    a.fileSize = size;
    a.root = std::make_unique<Node>();
    a.root->kind = "file";
    a.root->name = "file";
    a.root->range = {0, size};
    return *a.root;
}

Stream& add(Analysis& a, StreamKind k, std::string codec = {}) {
    Stream s;
    s.index = static_cast<int>(a.streams.size());
    s.id = static_cast<uint64_t>(s.index + 1);
    s.kind = k;
    s.codec = std::move(codec);
    s.language = "eng";
    a.streams.push_back(std::move(s));
    return a.streams.back();
}

std::vector<const Diagnostic*> with(const Analysis& a, std::string_view id) {
    std::vector<const Diagnostic*> out;
    for (const auto& d : a.diagnostics)
        if (d.id == id) out.push_back(&d);
    return out;
}

void run(Analysis& a, const std::vector<uint8_t>& bytes = {}) {
    auto src = ByteSource::fromMemory(bytes);
    runDiagnostics(*src, a);
}

void checkWellFormed(const Analysis& a) {
    for (const auto& d : a.diagnostics) {
        CHECK_FALSE(d.title.empty());
        CHECK_FALSE(d.explanation.empty());
        CHECK_FALSE(d.evidence.empty());
    }
}

// A minimal progressive MP4 tree: ftyp, moov(mvhd, trak(stbl...)), mdat.
struct Mp4 {
    Analysis a;
    Node* moov = nullptr;
    Node* mdat = nullptr;
    Node* trak = nullptr;
    Node* stbl = nullptr;
    explicit Mp4(bool moovFirst, bool withStss = true) {
        a.format = "isobmff";
        auto& r = root(a, 10000);
        r.addChild("box", "ftyp", {0, 32}, 8);
        if (moovFirst) {
            moov = &r.addChild("box", "moov", {32, 968}, 8);
            mdat = &r.addChild("box", "mdat", {1000, 9000}, 8);
        } else {
            mdat = &r.addChild("box", "mdat", {32, 9000}, 8);
            moov = &r.addChild("box", "moov", {9032, 968}, 8);
        }
        mdat->expanded = false;
        mdat->expand = [](Node&) { FAIL("mdat must never be expanded"); };
        auto& mvhd = moov->addChild("box", "mvhd", {moov->range.offset + 8, 108}, 8);
        mvhd.field("timescale", uint64_t{1000});
        trak = &moov->addChild("box", "trak", {moov->range.offset + 116, 800}, 8);
        auto& mdia = trak->addChild("box", "mdia", {trak->range.offset + 8, 700}, 8);
        auto& minf = mdia.addChild("box", "minf", {mdia.range.offset + 8, 600}, 8);
        stbl = &minf.addChild("box", "stbl", {minf.range.offset + 8, 500}, 8);
        if (withStss) stbl->addChild("box", "stss", {stbl->range.offset + 8, 20}, 12);
        auto& v = add(a, StreamKind::Video, "h264");
        v.node = trak;
        v.timescale = 24000;
    }
    void editList(std::vector<std::pair<int64_t, int64_t>> entries) {
        auto& edts = trak->addChild("box", "edts", {trak->range.offset + 708, 40}, 8);
        auto& elst = edts.addChild("box", "elst", {edts.range.offset + 8, 32}, 12);
        elst.field("entry_count", static_cast<uint64_t>(entries.size()));
        for (size_t i = 0; i < entries.size(); ++i) {
            elst.field(std::format("segment_duration[{}]", i), entries[i].first);
            elst.field(std::format("media_time[{}]", i), entries[i].second);
        }
    }
};

}  // namespace

TEST_CASE("moov-at-end fires only when moov follows mdat", "[diag]") {
    Mp4 bad(false);
    run(bad.a);
    auto d = with(bad.a, "moov-at-end");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->severity == Severity::Warning);
    CHECK(std::ranges::find(bad.moov->diagnostics, 0) != bad.moov->diagnostics.end());
    checkWellFormed(bad.a);

    Mp4 good(true);
    run(good.a);
    CHECK(with(good.a, "moov-at-end").empty());
}

TEST_CASE("no-seek-index for MP4 video without stss", "[diag]") {
    Mp4 bad(true, false);
    run(bad.a);
    auto d = with(bad.a, "no-seek-index");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->stream == 0);

    Mp4 good(true, true);
    run(good.a);
    CHECK(with(good.a, "no-seek-index").empty());

    Mp4 intra(true, false);
    intra.a.streams[0].codec = "prores";
    run(intra.a);
    CHECK(with(intra.a, "no-seek-index").empty());
}

TEST_CASE("no-seek-index for Matroska without Cues", "[diag]") {
    Analysis a;
    a.format = "matroska";
    auto& r = root(a, 1000);
    r.addChild("element", "EBML", {0, 40}, 5);
    auto& seg = r.addChild("element", "Segment", {40, 960}, 12);
    seg.addChild("element", "Info", {52, 40}, 4);
    run(a);
    REQUIRE(with(a, "no-seek-index").size() == 1);

    Analysis b;
    b.format = "matroska";
    auto& r2 = root(b, 1000);
    auto& seg2 = r2.addChild("element", "Segment", {0, 1000}, 12);
    seg2.addChild("element", "Cues", {900, 100}, 4);
    run(b);
    CHECK(with(b, "no-seek-index").empty());
}

TEST_CASE("no-seek-index for AVI without idx1 and FLAC without SEEKTABLE", "[diag]") {
    Analysis avi;
    avi.format = "riff";
    auto& r = root(avi, 1000);
    auto& riff = r.addChild("chunk", "RIFF", {0, 1000}, 12);
    riff.field("form_type", std::string("AVI "));
    riff.addChild("chunk", "LIST", {12, 100}, 12);
    run(avi);
    REQUIRE(with(avi, "no-seek-index").size() == 1);

    Analysis avi2;
    avi2.format = "riff";
    auto& r2 = root(avi2, 1000);
    auto& riff2 = r2.addChild("chunk", "RIFF", {0, 1000}, 12);
    riff2.field("form_type", std::string("AVI "));
    riff2.addChild("chunk", "idx1", {900, 100}, 8);
    run(avi2);
    CHECK(with(avi2, "no-seek-index").empty());

    Analysis wav;
    wav.format = "riff";
    wav.formatDetail = "WAVE";
    root(wav, 100).addChild("chunk", "RIFF", {0, 100}, 12).field("form_type", std::string("WAVE"));
    run(wav);
    CHECK(with(wav, "no-seek-index").empty());

    Analysis flac;
    flac.format = "flac";
    auto& fr = root(flac, 100);
    fr.addChild("block", "STREAMINFO", {4, 38}, 4);
    run(flac);
    auto d = with(flac, "no-seek-index");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->severity == Severity::Info);

    Analysis flac2;
    flac2.format = "flac";
    auto& fr2 = root(flac2, 100);
    fr2.addChild("block", "STREAMINFO", {4, 38}, 4);
    fr2.addChild("block", "SEEKTABLE", {42, 22}, 4);
    run(flac2);
    CHECK(with(flac2, "no-seek-index").empty());
}

TEST_CASE("duration-mismatch respects max(0.5 s, 2%)", "[diag]") {
    Analysis a;
    a.containerDurationSec = 100.0;
    add(a, StreamKind::Video).durationSec = 100.0;
    add(a, StreamKind::Audio).durationSec = 101.9;  // within 2 s
    add(a, StreamKind::Audio).durationSec = 97.5;   // 2.5 s off
    add(a, StreamKind::Subtitle).durationSec = 10.0;
    run(a);
    auto d = with(a, "duration-mismatch");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->stream == 2);

    Analysis b;
    b.containerDurationSec = 10.0;
    add(b, StreamKind::Audio).durationSec = 10.4;
    run(b);
    CHECK(with(b, "duration-mismatch").empty());
}

TEST_CASE("vfr-claimed-cfr detects varying deltas under a constant claim", "[diag]") {
    auto make = [](bool vary, bool claim) {
        Analysis a;
        auto& v = add(a, StreamKind::Video, "h264");
        v.timescale = 1000;
        if (claim) v.frameRate = 25.0;
        int64_t t = 0;
        for (int i = 0; i < 100; ++i) {
            v.samples.push_back({0, 1, t, t, i == 0});
            t += (vary && i % 3 == 0) ? 60 : 40;
        }
        run(a);
        return with(a, "vfr-claimed-cfr").size();
    };
    CHECK(make(true, true) == 1);
    CHECK(make(false, true) == 0);
    CHECK(make(true, false) == 0);

    Analysis b;
    auto& v = add(b, StreamKind::Video, "h264");
    v.timescale = 1000;
    v.codecParams.push_back({"fixed_frame_rate_flag", true, "1", {}, {}});
    for (int i = 0; i < 20; ++i) v.samples.push_back({0, 1, i * (i % 2 ? 30 : 50), 0, false});
    run(b);
    CHECK(with(b, "vfr-claimed-cfr").size() == 1);
}

TEST_CASE("edit-list-shift for empty edits and media_time offsets", "[diag]") {
    Mp4 empty(true);
    empty.editList({{500, -1}, {10000, 0}});
    run(empty.a);
    auto d = with(empty.a, "edit-list-shift");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->severity == Severity::Warning);
    CHECK(d[0]->stream == 0);
    CHECK(std::ranges::any_of(d[0]->evidence, [](const std::string& e) { return e.find("0.500 s") != std::string::npos; }));

    Mp4 shift(true);
    shift.editList({{10000, 2002}});
    run(shift.a);
    auto s = with(shift.a, "edit-list-shift");
    REQUIRE(s.size() == 1);
    CHECK(s[0]->severity == Severity::Info);

    Mp4 empty32(true);
    empty32.editList({{500, 0xFFFFFFFFll}, {10000, 0}});
    run(empty32.a);
    CHECK(with(empty32.a, "edit-list-shift").size() == 1);

    Mp4 trivial(true);
    trivial.editList({{10000, 0}});
    run(trivial.a);
    CHECK(with(trivial.a, "edit-list-shift").empty());
}

TEST_CASE("truncated-data reports the deepest damaged node and past-EOF samples", "[diag]") {
    Analysis a;
    auto& r = root(a, 1000);
    auto& outer = r.addChild("box", "moov", {0, 1200}, 8);
    auto& inner = outer.addChild("box", "trak", {8, 1192}, 8);
    auto& marked = r.addChild("box", "free", {0, 10}, 8);
    marked.truncated = true;
    auto& v = add(a, StreamKind::Video);
    v.samples.push_back({100, 50, 0, 0, true});
    v.samples.push_back({990, 50, 1, 1, false});
    run(a);
    auto d = with(a, "truncated-data");
    REQUIRE(d.size() == 3);
    CHECK(inner.diagnostics.size() == 1);
    CHECK(outer.diagnostics.empty());
    CHECK(marked.diagnostics.size() == 1);
    CHECK(std::ranges::any_of(d, [](const Diagnostic* x) { return x->stream == 0; }));

    Analysis ok;
    root(ok, 1000).addChild("box", "moov", {0, 1000}, 8);
    add(ok, StreamKind::Video).samples.push_back({0, 1000, 0, 0, true});
    run(ok);
    CHECK(with(ok, "truncated-data").empty());
}

TEST_CASE("diagnostics a parser already added are not duplicated", "[diag]") {
    Analysis a;
    auto& r = root(a, 100);
    auto& n = r.addChild("box", "moov", {0, 200}, 8);
    Diagnostic pre;
    pre.id = "truncated-data";
    pre.title = "parser said so";
    pre.explanation = "x";
    pre.evidence = {"x"};
    a.addDiagnostic(pre, &n);
    run(a);
    CHECK(with(a, "truncated-data").size() == 1);
    CHECK(diag::alreadyReported(a, "truncated-data", -1, &n));
}

TEST_CASE("trailing-padding distinguishes zeros from unknown bytes", "[diag]") {
    std::vector<uint8_t> zeros(120, 0);
    Analysis a;
    root(a, 120).addChild("box", "moov", {0, 100}, 8);
    run(a, zeros);
    auto d = with(a, "trailing-padding");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->severity == Severity::Info);
    REQUIRE(d[0]->range);
    CHECK(d[0]->range->offset == 100);
    CHECK(d[0]->range->size == 20);

    std::vector<uint8_t> junk(120, 0);
    junk[110] = 0x42;
    Analysis b;
    root(b, 120).addChild("box", "moov", {0, 100}, 8);
    run(b, junk);
    auto j = with(b, "trailing-padding");
    REQUIRE(j.size() == 1);
    CHECK(j[0]->severity == Severity::Warning);

    Analysis c;
    root(c, 120).addChild("box", "moov", {0, 120}, 8);
    run(c, zeros);
    CHECK(with(c, "trailing-padding").empty());
}

TEST_CASE("audio-video-start-offset beyond 100 ms", "[diag]") {
    Analysis a;
    add(a, StreamKind::Video).startSec = 0.0;
    add(a, StreamKind::Audio).startSec = 0.05;
    add(a, StreamKind::Audio).startSec = 0.3;
    run(a);
    auto d = with(a, "audio-video-start-offset");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->stream == 2);
}

TEST_CASE("missing-language is info for und or empty audio and subtitles", "[diag]") {
    Analysis a;
    add(a, StreamKind::Video).language = "";
    add(a, StreamKind::Audio).language = "und";
    add(a, StreamKind::Subtitle).language = "";
    add(a, StreamKind::Audio);  // eng
    run(a);
    auto d = with(a, "missing-language");
    REQUIRE(d.size() == 2);
    for (auto* x : d) CHECK(x->severity == Severity::Info);
    CHECK(d[0]->stream == 1);
    CHECK(d[1]->stream == 2);
}

TEST_CASE("default-flag-conflict per kind", "[diag]") {
    Analysis a;
    add(a, StreamKind::Audio).isDefault = true;
    add(a, StreamKind::Audio).isDefault = true;
    add(a, StreamKind::Video).isDefault = true;
    add(a, StreamKind::Subtitle).isDefault = true;
    run(a);
    auto d = with(a, "default-flag-conflict");
    REQUIRE(d.size() == 1);
    CHECK(d[0]->stream == 1);
    checkWellFormed(a);

    Analysis b;
    add(b, StreamKind::Audio).isDefault = true;
    add(b, StreamKind::Audio);
    run(b);
    CHECK(with(b, "default-flag-conflict").empty());
}

TEST_CASE("empty analysis produces no diagnostics and no crash", "[diag]") {
    Analysis a;
    run(a);
    CHECK(a.diagnostics.empty());
}
