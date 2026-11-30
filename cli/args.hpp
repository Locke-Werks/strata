// Command-line parsing for strata.exe, header-only so the tests can include it
// without linking the executable.
#pragma once

#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace strata::cli {

enum class OutFormat { Text, Json };
enum class FailOn { None, Warning, Error };

struct Args {
    OutFormat format = OutFormat::Text;
    bool tree = true;
    int depth = -1;
    bool expandAll = false;
    bool codec = true;
    bool index = true;
    std::string output;  // file or directory, empty = stdout
    FailOn failOn = FailOn::None;
    bool quiet = false;
    bool version = false;
    bool help = false;
    std::vector<std::string> inputs;
};

struct ParseResult {
    Args args;
    std::string error;  // non-empty means usage error (exit 2)
    [[nodiscard]] bool ok() const { return error.empty(); }
};

inline constexpr std::string_view kUsage =
    "usage: strata [options] <file|glob>...\n"
    "\n"
    "  --text            text report (default)\n"
    "  --json            JSON report; several inputs give a JSON array\n"
    "  --tree, --no-tree include or omit the structure tree\n"
    "  --depth N         limit tree depth (0 = root only)\n"
    "  --expand-all      expand lazily parsed nodes (slow on huge files)\n"
    "  --no-codec        skip codec parameter decoding\n"
    "  --no-index        skip the per-sample index\n"
    "  -o <file|dir>     write to a file, or one report per input into a directory\n"
    "  --fail-on L       exit 3 if any diagnostic is at level L or above (warning|error)\n"
    "  --quiet           no progress or error messages on stderr\n"
    "  --version         print version\n"
    "  --help            this text\n"
    "\n"
    "Globs: * and ? in the file name, ** for any number of directories.\n"
    "Exit codes: 0 ok, 1 I/O or unrecognized format, 2 usage, 3 --fail-on threshold hit.\n";

inline ParseResult parseArgs(const std::vector<std::string>& argv) {
    ParseResult r;
    Args& a = r.args;
    bool endOfOptions = false;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& s = argv[i];
        auto needValue = [&](std::string_view opt) -> std::optional<std::string> {
            if (i + 1 >= argv.size()) {
                r.error = std::string(opt) + " needs a value";
                return std::nullopt;
            }
            return argv[++i];
        };
        if (endOfOptions || s.empty() || s[0] != '-' || s == "-") {
            a.inputs.push_back(s);
            continue;
        }
        if (s == "--") endOfOptions = true;
        else if (s == "--json") a.format = OutFormat::Json;
        else if (s == "--text") a.format = OutFormat::Text;
        else if (s == "--tree") a.tree = true;
        else if (s == "--no-tree") a.tree = false;
        else if (s == "--expand-all") a.expandAll = true;
        else if (s == "--no-codec") a.codec = false;
        else if (s == "--no-index") a.index = false;
        else if (s == "--quiet" || s == "-q") a.quiet = true;
        else if (s == "--version" || s == "-V") a.version = true;
        else if (s == "--help" || s == "-h" || s == "/?") a.help = true;
        else if (s == "--depth") {
            auto v = needValue(s);
            if (!v) return r;
            int n = 0;
            auto [p, ec] = std::from_chars(v->data(), v->data() + v->size(), n);
            if (ec != std::errc{} || p != v->data() + v->size() || n < 0) {
                r.error = "--depth needs a non-negative integer, got '" + *v + "'";
                return r;
            }
            a.depth = n;
        } else if (s == "-o" || s == "--output") {
            auto v = needValue(s);
            if (!v) return r;
            a.output = *v;
        } else if (s == "--fail-on") {
            auto v = needValue(s);
            if (!v) return r;
            if (*v == "warning") a.failOn = FailOn::Warning;
            else if (*v == "error") a.failOn = FailOn::Error;
            else {
                r.error = "--fail-on takes warning or error, got '" + *v + "'";
                return r;
            }
        } else {
            r.error = "unknown option '" + s + "'";
            return r;
        }
    }
    if (!a.help && !a.version && a.inputs.empty()) r.error = "no input files";
    return r;
}

// Glob matching on one path segment: '*' and '?' only, case-insensitive ASCII
// because Windows file names are.
inline bool globMatch(std::string_view pat, std::string_view name) {
    auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
    size_t p = 0, n = 0, starP = std::string_view::npos, starN = 0;
    while (n < name.size()) {
        if (p < pat.size() && (pat[p] == '?' || lower(pat[p]) == lower(name[n]))) {
            ++p; ++n;
        } else if (p < pat.size() && pat[p] == '*') {
            starP = p++;
            starN = n;
        } else if (starP != std::string_view::npos) {
            p = starP + 1;
            n = ++starN;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

inline bool hasWildcard(std::string_view s) { return s.find_first_of("*?") != std::string_view::npos; }

}  // namespace strata::cli
