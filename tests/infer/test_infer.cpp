#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

#include "../../infer/infer_rules.hpp"
#include "strata/pipeline.hpp"

using namespace strata;

namespace {

Stream& add(Analysis& a, StreamKind k, std::string codec = {}) {
    Stream s;
    s.index = static_cast<int>(a.streams.size());
    s.id = static_cast<uint64_t>(s.index + 1);
    s.kind = k;
    s.codec = std::move(codec);
    a.streams.push_back(std::move(s));
    return a.streams.back();
}

const Role* find(const Analysis& a, int stream, RoleKind k) {
    for (const auto& r : a.roles)
        if (r.stream == stream && r.kind == k) return &r;
    return nullptr;
}

size_t countFor(const Analysis& a, int stream) {
    return static_cast<size_t>(std::ranges::count_if(a.roles, [&](const Role& r) { return r.stream == stream; }));
}

bool evidenceHas(const Role& r, std::string_view needle) {
    return std::ranges::any_of(r.evidence, [&](const std::string& e) { return e.find(needle) != std::string::npos; });
}

void run(Analysis& a, std::span<const uint8_t> bytes = {}) {
    auto src = ByteSource::fromMemory(bytes);
    inferRoles(*src, a);
}

}  // namespace

TEST_CASE("declared flags become declared roles with confidence 1", "[infer]") {
    Analysis a;
    auto& v = add(a, StreamKind::Video, "h264");
    v.isDefault = true;
    auto& forced = add(a, StreamKind::Subtitle, "subrip");
    forced.isForced = true;
    auto& sdh = add(a, StreamKind::Subtitle, "subrip");
    sdh.hearingImpaired = true;
    auto& ad = add(a, StreamKind::Audio, "aac");
    ad.visualImpaired = true;
    auto& com = add(a, StreamKind::Audio, "aac");
    com.commentary = true;
    run(a);

    auto* mv = find(a, 0, RoleKind::MainVideo);
    REQUIRE(mv);
    CHECK(mv->tier == RoleTier::Declared);
    CHECK(mv->confidence == 1.0);
    CHECK(evidenceHas(*mv, "default flag"));
    REQUIRE(find(a, 1, RoleKind::ForcedSubtitles));
    CHECK(find(a, 1, RoleKind::ForcedSubtitles)->tier == RoleTier::Declared);
    REQUIRE(find(a, 2, RoleKind::SDH));
    REQUIRE(find(a, 3, RoleKind::AudioDescription));
    CHECK(find(a, 3, RoleKind::AudioDescription)->tier == RoleTier::Declared);
    REQUIRE(find(a, 4, RoleKind::Commentary));
    CHECK(find(a, 4, RoleKind::Commentary)->tier == RoleTier::Declared);
}

TEST_CASE("visual-impaired flag on a subtitle is not audio description", "[infer]") {
    Analysis a;
    add(a, StreamKind::Subtitle).visualImpaired = true;
    run(a);
    CHECK_FALSE(find(a, 0, RoleKind::AudioDescription));
}

TEST_CASE("default on a non-first video is not declared main video", "[infer]") {
    Analysis a;
    add(a, StreamKind::Video, "h264");
    add(a, StreamKind::Video, "h264").isDefault = true;
    run(a);
    auto* r = find(a, 1, RoleKind::MainVideo);
    CHECK((r == nullptr || r->tier == RoleTier::Inferred));
    // The first video still gets an inferred main role.
    REQUIRE(find(a, 0, RoleKind::MainVideo));
    CHECK(find(a, 0, RoleKind::MainVideo)->tier == RoleTier::Inferred);
}

TEST_CASE("handler types tmcd and chap are declared", "[infer]") {
    Analysis a;
    auto& t = add(a, StreamKind::Data);
    t.handler = "tmcd";
    auto& c = add(a, StreamKind::Data);
    c.handler = "chap";
    add(a, StreamKind::Data).handler = "meta";
    run(a);
    REQUIRE(find(a, 0, RoleKind::Timecode));
    CHECK(evidenceHas(*find(a, 0, RoleKind::Timecode), "handler type 'tmcd'"));
    REQUIRE(find(a, 1, RoleKind::Chapters));
    CHECK(countFor(a, 2) == 0);
}

TEST_CASE("timecode referenced by video is inferred, and declared wins when both", "[infer]") {
    Analysis a;
    auto& v = add(a, StreamKind::Video, "h264");
    v.refs.push_back({"tmcd", 1, {}});
    v.refs.push_back({"tmcd", 2, {}});
    add(a, StreamKind::Data);
    add(a, StreamKind::Data).handler = "tmcd";
    run(a);
    auto* inf = find(a, 1, RoleKind::Timecode);
    REQUIRE(inf);
    CHECK(inf->tier == RoleTier::Inferred);
    CHECK(evidenceHas(*inf, "'tmcd'"));
    auto* dec = find(a, 2, RoleKind::Timecode);
    REQUIRE(dec);
    CHECK(dec->tier == RoleTier::Declared);
    CHECK(std::ranges::count_if(a.roles, [](const Role& r) { return r.stream == 2 && r.kind == RoleKind::Timecode; }) == 1);
}

TEST_CASE("font attachments by MIME or extension are declared", "[infer]") {
    Analysis a;
    auto& m = add(a, StreamKind::Attachment);
    m.tags["filename"] = "blob.bin";
    m.tags["mimetype"] = "application/x-truetype-font";
    auto& e = add(a, StreamKind::Attachment);
    e.tags["filename"] = "Font.OTF";
    auto& img = add(a, StreamKind::Attachment);
    img.tags["filename"] = "cover.jpg";
    img.tags["mimetype"] = "image/jpeg";
    run(a);
    REQUIRE(find(a, 0, RoleKind::AttachedFont));
    CHECK(evidenceHas(*find(a, 0, RoleKind::AttachedFont), "MIME type"));
    REQUIRE(find(a, 1, RoleKind::AttachedFont));
    CHECK(find(a, 1, RoleKind::AttachedFont)->tier == RoleTier::Declared);
    CHECK_FALSE(find(a, 2, RoleKind::AttachedFont));
}

TEST_CASE("Dolby Vision enhancement layer is declared via vdep", "[infer]") {
    Analysis a;
    auto& bl = add(a, StreamKind::Video, "hevc");
    bl.isDefault = true;
    bl.width = 3840;
    bl.height = 2160;
    auto& el = add(a, StreamKind::Video, "hevc");
    el.refs.push_back({"vdep", 0, {}});
    el.width = 3840;
    el.height = 2160;
    run(a);
    auto* r = find(a, 1, RoleKind::EnhancementLayer);
    REQUIRE(r);
    CHECK(r->tier == RoleTier::Declared);
    CHECK_FALSE(find(a, 1, RoleKind::AlternateAngle));
}

TEST_CASE("track names are inferred, never declared", "[infer]") {
    Analysis a;
    add(a, StreamKind::Audio, "aac").isDefault = true;
    add(a, StreamKind::Audio, "aac").name = "Director's Commentary";
    add(a, StreamKind::Subtitle).name = "English (Forced)";
    add(a, StreamKind::Subtitle).name = "English SDH";
    add(a, StreamKind::Subtitle).name = "Accented";
    run(a);
    auto* c = find(a, 1, RoleKind::Commentary);
    REQUIRE(c);
    CHECK(c->tier == RoleTier::Inferred);
    CHECK(evidenceHas(*c, "contains 'commentary'"));
    REQUIRE(find(a, 2, RoleKind::ForcedSubtitles));
    CHECK(find(a, 2, RoleKind::ForcedSubtitles)->tier == RoleTier::Inferred);
    REQUIRE(find(a, 3, RoleKind::SDH));
    CHECK_FALSE(find(a, 4, RoleKind::SDH));  // "cc" inside a word does not count
}

TEST_CASE("declared role suppresses inferred one of the same kind and group", "[infer]") {
    Analysis a;
    auto& s = add(a, StreamKind::Subtitle);
    s.isForced = true;
    s.name = "Forced";
    run(a);
    auto* r = find(a, 0, RoleKind::ForcedSubtitles);
    REQUIRE(r);
    CHECK(r->tier == RoleTier::Declared);
    CHECK(countFor(a, 0) == 1);

    Analysis b;
    add(b, StreamKind::Audio, "aac").visualImpaired = true;
    run(b);
    CHECK_FALSE(find(b, 0, RoleKind::MainAudio));
}

TEST_CASE("one stream may carry several roles", "[infer]") {
    Analysis a;
    auto& s = add(a, StreamKind::Subtitle);
    s.isForced = true;
    s.hearingImpaired = true;
    run(a);
    CHECK(find(a, 0, RoleKind::ForcedSubtitles));
    CHECK(find(a, 0, RoleKind::SDH));
}

TEST_CASE("ASS style font matching an attachment is inferred", "[infer]") {
    std::string script =
        "[Script Info]\r\nTitle: x\r\n\r\n[V4+ Styles]\r\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour\r\n"
        "Style: Default,Open Sans Semibold,20,&H00FFFFFF\r\n"
        "Style: Sign,@Komika Axis,30,&H00FFFFFF\r\n";
    std::vector<uint8_t> bytes(script.begin(), script.end());
    Analysis a;
    auto& sub = add(a, StreamKind::Subtitle, "ass");
    sub.codecConfig = ByteRange{0, bytes.size()};
    auto& f1 = add(a, StreamKind::Attachment);
    f1.tags["filename"] = "OpenSans-Semibold.bin";
    auto& f2 = add(a, StreamKind::Attachment);
    f2.tags["filename"] = "komikaaxis.dat";
    auto& f3 = add(a, StreamKind::Attachment);
    f3.tags["filename"] = "Arial.bin";
    run(a, bytes);
    auto* r1 = find(a, 1, RoleKind::AttachedFont);
    REQUIRE(r1);
    CHECK(r1->tier == RoleTier::Inferred);
    CHECK(evidenceHas(*r1, "Open Sans Semibold"));
    REQUIRE(find(a, 2, RoleKind::AttachedFont));
    CHECK_FALSE(find(a, 3, RoleKind::AttachedFont));
}

TEST_CASE("ASS rule ignores non-ASS subtitles", "[infer]") {
    std::string script = "[V4+ Styles]\nStyle: Default,Arial,20\n";
    std::vector<uint8_t> bytes(script.begin(), script.end());
    Analysis a;
    add(a, StreamKind::Subtitle, "subrip").codecConfig = ByteRange{0, bytes.size()};
    add(a, StreamKind::Attachment).tags["filename"] = "arial.bin";
    run(a, bytes);
    CHECK_FALSE(find(a, 1, RoleKind::AttachedFont));
}

TEST_CASE("disabled unreferenced stream gets an Unknown role with evidence", "[infer]") {
    Analysis a;
    add(a, StreamKind::Data).isEnabled = false;
    auto& ref = add(a, StreamKind::Data);
    ref.isEnabled = false;
    add(a, StreamKind::Video, "h264").refs.push_back({"tmcd", 1, {}});
    add(a, StreamKind::Data);  // enabled
    run(a);
    auto* r = find(a, 0, RoleKind::Unknown);
    REQUIRE(r);
    CHECK(evidenceHas(*r, "disabled"));
    CHECK_FALSE(find(a, 1, RoleKind::Unknown));
    CHECK(countFor(a, 3) == 0);
}

TEST_CASE("sparse subtitle against same-language sibling is inferred forced", "[infer]") {
    Analysis a;
    auto& full = add(a, StreamKind::Subtitle);
    full.language = "eng";
    full.sampleCount = 800;
    auto& sparse = add(a, StreamKind::Subtitle);
    sparse.language = "eng";
    sparse.sampleCount = 12;
    auto& other = add(a, StreamKind::Subtitle);
    other.language = "fre";
    other.sampleCount = 12;
    run(a);
    auto* r = find(a, 1, RoleKind::ForcedSubtitles);
    REQUIRE(r);
    CHECK(r->tier == RoleTier::Inferred);
    CHECK(evidenceHas(*r, "800"));
    CHECK_FALSE(find(a, 0, RoleKind::ForcedSubtitles));
    // No runtime and no sibling: the French track stays unclassified.
    CHECK_FALSE(find(a, 2, RoleKind::ForcedSubtitles));
}

TEST_CASE("subtitle density against runtime", "[infer]") {
    Analysis a;
    a.containerDurationSec = 6000.0;  // 100 minutes
    auto& sparse = add(a, StreamKind::Subtitle);
    sparse.timescale = 1000;
    for (int i = 0; i < 15; ++i) sparse.samples.push_back({0, 10, i * 400000, i * 400000, true});
    auto& dense = add(a, StreamKind::Subtitle);
    dense.sampleCount = 1200;
    run(a);
    auto* r = find(a, 0, RoleKind::ForcedSubtitles);
    REQUIRE(r);
    CHECK(evidenceHas(*r, "runtime"));
    CHECK_FALSE(find(a, 1, RoleKind::ForcedSubtitles));
    CHECK(find(a, 1, RoleKind::FullSubtitles));
}

TEST_CASE("second video with same resolution, not default, is alternate angle", "[infer]") {
    Analysis a;
    auto& v1 = add(a, StreamKind::Video, "h264");
    v1.isDefault = true;
    v1.width = 1920;
    v1.height = 1080;
    auto& v2 = add(a, StreamKind::Video, "h264");
    v2.width = 1920;
    v2.height = 1080;
    auto& v3 = add(a, StreamKind::Video, "h264");
    v3.width = 640;
    v3.height = 360;
    run(a);
    auto* r = find(a, 1, RoleKind::AlternateAngle);
    REQUIRE(r);
    CHECK(evidenceHas(*r, "1920x1080"));
    CHECK_FALSE(find(a, 2, RoleKind::AlternateAngle));
}

TEST_CASE("single-frame still video is a thumbnail", "[infer]") {
    Analysis a;
    auto& v = add(a, StreamKind::Video, "h264");
    v.isDefault = true;
    auto& t = add(a, StreamKind::Video, "mjpeg");
    t.sampleCount = 1;
    auto& m = add(a, StreamKind::Video, "mjpeg");
    m.sampleCount = 500;
    run(a);
    REQUIRE(find(a, 1, RoleKind::Thumbnail));
    CHECK(find(a, 1, RoleKind::Thumbnail)->tier == RoleTier::Inferred);
    CHECK_FALSE(find(a, 2, RoleKind::Thumbnail));
    CHECK_FALSE(find(a, 0, RoleKind::Thumbnail));
}

TEST_CASE("main audio, ambiguous second audio, and dub", "[infer]") {
    Analysis a;
    auto& main = add(a, StreamKind::Audio, "aac");
    main.isDefault = true;
    main.language = "eng";
    main.original = true;
    add(a, StreamKind::Audio, "aac").language = "eng";
    add(a, StreamKind::Audio, "aac").language = "ger";
    run(a);
    auto* m = find(a, 0, RoleKind::MainAudio);
    REQUIRE(m);
    CHECK(m->tier == RoleTier::Inferred);
    auto* u = find(a, 1, RoleKind::Unknown);
    REQUIRE(u);
    CHECK(evidenceHas(*u, "not guessing"));
    CHECK_FALSE(find(a, 1, RoleKind::Commentary));
    CHECK_FALSE(find(a, 1, RoleKind::Dub));
    REQUIRE(find(a, 2, RoleKind::Dub));
}

TEST_CASE("commentary-titled audio is not picked as main audio", "[infer]") {
    Analysis a;
    add(a, StreamKind::Audio, "aac").name = "Commentary";
    add(a, StreamKind::Audio, "aac");
    run(a);
    CHECK_FALSE(find(a, 0, RoleKind::MainAudio));
    CHECK(find(a, 1, RoleKind::MainAudio));
}

TEST_CASE("every inferred role carries evidence and a rule id", "[infer]") {
    Analysis a;
    a.containerDurationSec = 100;
    add(a, StreamKind::Video, "h264");
    add(a, StreamKind::Audio, "aac");
    add(a, StreamKind::Subtitle).sampleCount = 2;
    run(a);
    REQUIRE_FALSE(a.roles.empty());
    for (const auto& r : a.roles) {
        CHECK_FALSE(r.evidence.empty());
        CHECK_FALSE(r.rule.empty());
        if (r.tier == RoleTier::Declared) CHECK(r.confidence == 1.0);
        else CHECK(r.confidence < 1.0);
    }
}

TEST_CASE("rule set exposes stable unique ids", "[infer]") {
    auto rules = infer::makeRules();
    std::vector<std::string> ids;
    for (const auto& r : rules) ids.emplace_back(r->id());
    auto sorted = ids;
    std::ranges::sort(sorted);
    CHECK(std::ranges::adjacent_find(sorted) == sorted.end());
    CHECK(std::ranges::find(ids, "declared-flags") != ids.end());
}

TEST_CASE("merge folds duplicate inferred roles", "[infer]") {
    Role a{0, RoleKind::Commentary, RoleTier::Inferred, 0.4, "x", {"e1"}};
    Role b{0, RoleKind::Commentary, RoleTier::Inferred, 0.7, "y", {"e2", "e1"}};
    auto out = infer::mergeRoles({a, b});
    REQUIRE(out.size() == 1);
    CHECK(out[0].confidence == 0.7);
    CHECK(out[0].evidence.size() == 2);
}
