#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "strata/report.hpp"

using namespace strata;
using nlohmann::json;

namespace {

Analysis makeAnalysis() {
    Analysis a;
    a.path = "C:/media/clip.mp4";
    a.fileSize = 4096;
    a.format = "isobmff";
    a.formatDetail = "MP4 (isom, avc1)";
    a.containerDurationSec = 2.5;

    a.root = std::make_unique<Node>();
    a.root->kind = "file";
    a.root->name = "file";
    a.root->range = {0, 4096};
    auto& ftyp = a.root->addChild("box", "ftyp", {0, 24}, 8);
    ftyp.field("major_brand", std::string("isom"), "isom", ByteRange{8, 4});
    auto& moov = a.root->addChild("box", "moov", {24, 1000}, 8);
    moov.label = "Movie Box";
    auto& trak = moov.addChild("box", "trak", {32, 900}, 8);
    trak.addChild("box", "tkhd", {40, 92}, 8);
    auto& mdat = a.root->addChild("box", "mdat", {1024, 3072}, 8);
    mdat.expanded = false;
    mdat.expand = [](Node& n) { n.addChild("frame", "sample", {1032, 100}, 0); };

    Stream v;
    v.index = 0;
    v.id = 1;
    v.kind = StreamKind::Video;
    v.codec = "h264";
    v.codecTag = "avc1";
    v.language = "und";
    v.isDefault = true;
    v.width = 1920;
    v.height = 1080;
    v.frameRate = 24.0;
    v.node = &trak;
    v.codecParams.push_back(Field{"profile", std::string("High"), "High", std::nullopt, {}});
    v.samples = {{1032, 100, 0, 0, true}, {1132, 50, 512, 1024, false}, {1182, 60, 1024, 512, true}};
    v.refs.push_back({"tmcd", 1, {}});
    a.streams.push_back(v);

    Stream t;
    t.index = 1;
    t.id = 2;
    t.kind = StreamKind::Timecode;
    t.codec = "tmcd";
    a.streams.push_back(t);

    a.roles.push_back({0, RoleKind::MainVideo, RoleTier::Declared, 1.0, "default-flag", {}});
    a.roles.push_back({1, RoleKind::Timecode, RoleTier::Inferred, 0.9, "tref-tmcd", {"tref tmcd from track 1"}});

    Diagnostic d;
    d.id = "moov-at-end";
    d.severity = Severity::Warning;
    d.title = "Movie header follows media data";
    d.explanation = "Progressive playback must fetch the end of the file first.";
    d.evidence = {"moov at 24"};
    d.range = ByteRange{24, 1000};
    a.addDiagnostic(d, &moov);
    return a;
}

}  // namespace

TEST_CASE("JSON report round trips and carries the schema", "[report]") {
    auto a = makeAnalysis();
    auto j = json::parse(toJson(a));
    CHECK(j["schema"] == kReportSchemaVersion);
    CHECK(j["strata_version"] == STRATA_VERSION);
    CHECK(j["file"]["format"] == "isobmff");
    CHECK(j["file"]["duration"] == 2.5);
    REQUIRE(j["streams"].size() == 2);
    const auto& s = j["streams"][0];
    CHECK(s["flags"]["default"] == true);
    CHECK(s["width"] == 1920);
    CHECK(s["codec_params"][0]["name"] == "profile");
    CHECK(s["codec_params"][0]["range"].is_null());
    CHECK(s["samples_summary"]["count"] == 3);
    CHECK(s["samples_summary"]["last_dts"] == 1024);
    CHECK(s["samples_summary"]["keyframes"] == 2);
    CHECK_FALSE(s.contains("samples"));
    CHECK(s["refs"][0]["type"] == "tmcd");
    CHECK(s["node_path"] == "/moov/trak");
    CHECK(j["streams"][1]["width"].is_null());

    REQUIRE(j["roles"].size() == 2);
    CHECK(j["roles"][1]["tier"] == "inferred");
    CHECK(j["roles"][1]["evidence"][0] == "tref tmcd from track 1");

    REQUIRE(j["diagnostics"].size() == 1);
    CHECK(j["diagnostics"][0]["node_path"] == "/moov");
    CHECK(j["diagnostics"][0]["range"]["offset"] == 24);

    const auto& tree = j["tree"];
    CHECK(tree["children"].size() == 3);
    CHECK(tree["children"][0]["fields"][0]["value"] == "isom");
    CHECK(tree["children"][1]["diagnostics"][0] == 0);
    CHECK(tree["children"][2]["lazy"] == true);
    CHECK_FALSE(tree["children"][1].contains("lazy"));
}

TEST_CASE("JSON options: samples, lazy expansion, depth, fields, tree", "[report]") {
    auto a = makeAnalysis();
    ReportOptions o;
    o.includeSamples = true;
    auto j = json::parse(toJson(a, o));
    CHECK(j["streams"][0]["samples"].size() == 3);

    o = {};
    o.maxDepth = 1;
    j = json::parse(toJson(a, o));
    CHECK(j["tree"]["children"][1]["children"].empty());
    CHECK(j["tree"]["children"][1]["children_omitted"] == 1);

    o = {};
    o.includeFields = false;
    j = json::parse(toJson(a, o));
    CHECK_FALSE(j["tree"]["children"][0].contains("fields"));

    o = {};
    o.includeTree = false;
    j = json::parse(toJson(a, o));
    CHECK_FALSE(j.contains("tree"));

    o = {};
    o.expandLazy = true;
    j = json::parse(toJson(a, o));
    CHECK_FALSE(j["tree"]["children"][2].contains("lazy"));
    CHECK(j["tree"]["children"][2]["children"][0]["name"] == "sample");
}

TEST_CASE("Text report separates declared and inferred roles", "[report]") {
    auto a = makeAnalysis();
    auto t = toText(a);
    CHECK(t.find("Format:    isobmff (MP4 (isom, avc1))") != std::string::npos);
    CHECK(t.find("1920x1080") != std::string::npos);
    auto decl = t.find("Declared (stated by the file)");
    auto inf = t.find("Inferred (Strata's reading");
    REQUIRE(decl != std::string::npos);
    REQUIRE(inf != std::string::npos);
    CHECK(decl < inf);
    CHECK(t.find("evidence: tref tmcd from track 1") != std::string::npos);
    CHECK(t.find("moov-at-end: Movie header follows media data") != std::string::npos);
    CHECK(t.find("Progressive playback") != std::string::npos);
    CHECK(t.find("  moov [box] @0x00000018 size 1000 (header 8)  Movie Box") != std::string::npos);
    CHECK(t.find("major_brand = isom") != std::string::npos);
    CHECK(t.find("(lazy, not expanded)") != std::string::npos);
    CHECK(toText(a) == t);  // deterministic
}

TEST_CASE("Text report respects depth limit", "[report]") {
    auto a = makeAnalysis();
    ReportOptions o;
    o.maxDepth = 1;
    auto t = toText(a, o);
    CHECK(t.find("trak [box]") == std::string::npos);
    CHECK(t.find("1 children omitted") != std::string::npos);
}

TEST_CASE("Empty analysis is reported without crashing", "[report]") {
    Analysis a;
    auto j = json::parse(toJson(a));
    CHECK(j["tree"].is_null());
    CHECK(j["streams"].empty());
    CHECK(toText(a).find("(none)") != std::string::npos);
}
