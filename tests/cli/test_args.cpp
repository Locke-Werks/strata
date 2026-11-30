#include <catch2/catch_test_macros.hpp>

#include "../../cli/args.hpp"

using namespace strata::cli;

TEST_CASE("Defaults are text with tree", "[cli]") {
    auto r = parseArgs({"a.mp4"});
    REQUIRE(r.ok());
    CHECK(r.args.format == OutFormat::Text);
    CHECK(r.args.tree);
    CHECK(r.args.depth == -1);
    CHECK(r.args.inputs == std::vector<std::string>{"a.mp4"});
}

TEST_CASE("All options parse", "[cli]") {
    auto r = parseArgs({"--json", "--no-tree", "--depth", "3", "--expand-all", "--no-codec", "--no-index",
                        "-o", "out", "--fail-on", "warning", "--quiet", "x.mkv", "y*.ts"});
    REQUIRE(r.ok());
    const auto& a = r.args;
    CHECK(a.format == OutFormat::Json);
    CHECK_FALSE(a.tree);
    CHECK(a.depth == 3);
    CHECK(a.expandAll);
    CHECK_FALSE(a.codec);
    CHECK_FALSE(a.index);
    CHECK(a.output == "out");
    CHECK(a.failOn == FailOn::Warning);
    CHECK(a.quiet);
    CHECK(a.inputs.size() == 2);
}

TEST_CASE("Usage errors", "[cli]") {
    CHECK_FALSE(parseArgs({}).ok());
    CHECK_FALSE(parseArgs({"--bogus", "a"}).ok());
    CHECK_FALSE(parseArgs({"--depth", "x", "a"}).ok());
    CHECK_FALSE(parseArgs({"--depth", "-1", "a"}).ok());
    CHECK_FALSE(parseArgs({"a", "--depth"}).ok());
    CHECK_FALSE(parseArgs({"--fail-on", "info", "a"}).ok());
    CHECK(parseArgs({"--help"}).ok());
    CHECK(parseArgs({"--version"}).args.version);
}

TEST_CASE("Later format flag wins and -- ends options", "[cli]") {
    auto r = parseArgs({"--json", "--text", "--", "--weird.mp4"});
    REQUIRE(r.ok());
    CHECK(r.args.format == OutFormat::Text);
    CHECK(r.args.inputs == std::vector<std::string>{"--weird.mp4"});
}

TEST_CASE("Glob matching", "[cli]") {
    CHECK(globMatch("*.mp4", "clip.MP4"));
    CHECK(globMatch("c?ip.*", "clip.mkv"));
    CHECK(globMatch("*", ""));
    CHECK_FALSE(globMatch("*.mp4", "clip.mkv"));
    CHECK(globMatch("a*b*c", "axxbyyc"));
    CHECK_FALSE(globMatch("a*b*c", "axxbyy"));
    CHECK(hasWildcard("dir/*.ts"));
    CHECK_FALSE(hasWildcard("dir/a.ts"));
}
