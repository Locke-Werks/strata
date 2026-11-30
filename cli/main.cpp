#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "args.hpp"
#include "strata/pipeline.hpp"
#include "strata/report.hpp"

namespace fs = std::filesystem;
using namespace strata;

namespace {

fs::path u8path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string u8str(const fs::path& p) {
    auto u = p.generic_u8string();
    return {u.begin(), u.end()};
}

void expandSegments(const fs::path& base, const std::vector<std::string>& segs, size_t i,
                    std::vector<std::string>& out) {
    std::error_code ec;
    if (i == segs.size()) {
        if (fs::is_regular_file(base, ec)) out.push_back(u8str(base));
        return;
    }
    const std::string& seg = segs[i];
    const fs::path dir = base.empty() ? fs::path(".") : base;
    if (seg == "**") {
        expandSegments(base, segs, i + 1, out);  // zero directories
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            if (it->is_directory(ec)) expandSegments(base / it->path().lexically_relative(dir), segs, i + 1, out);
        }
        return;
    }
    if (!cli::hasWildcard(seg)) {
        expandSegments(base / u8path(seg), segs, i + 1, out);
        return;
    }
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        auto name = it->path().filename().u8string();
        if (cli::globMatch(seg, std::string(name.begin(), name.end())))
            expandSegments(base / it->path().filename(), segs, i + 1, out);
    }
}

// Windows shells pass wildcards through unexpanded, so the CLI does it.
std::vector<std::string> expandGlob(const std::string& pattern) {
    if (!cli::hasWildcard(pattern)) return {pattern};
    std::vector<std::string> segs;
    std::string cur;
    for (char c : pattern) {
        if (c == '/' || c == '\\') {
            segs.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    segs.push_back(cur);
    fs::path base;
    size_t i = 0;
    // A leading empty segment means an absolute POSIX-style path; "C:" is a drive.
    for (; i < segs.size() && !cli::hasWildcard(segs[i]) && segs[i] != "**"; ++i) {
        if (i == 0 && segs[i].empty()) base = "/";
        else if (i == 0 && segs[i].size() == 2 && segs[i][1] == ':') base = u8path(segs[i] + "/");
        else base /= u8path(segs[i]);
    }
    std::vector<std::string> out;
    expandSegments(base, segs, i, out);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool writeFile(const fs::path& p, const std::string& data) {
    std::ofstream f(p, std::ios::binary);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(f);
}

int run(const std::vector<std::string>& argv) {
    auto pr = cli::parseArgs(argv);
    const auto& a = pr.args;
    if (!pr.ok()) {
        std::fprintf(stderr, "strata: %s\n\n%s", pr.error.c_str(), cli::kUsage.data());
        return 2;
    }
    if (a.help) {
        std::fputs(cli::kUsage.data(), stdout);
        return 0;
    }
    if (a.version) {
        std::printf("strata %s\n", STRATA_VERSION);
        return 0;
    }

    std::vector<std::string> files;
    int status = 0;
    for (const auto& in : a.inputs) {
        auto e = expandGlob(in);
        if (e.empty()) {
            if (!a.quiet) std::fprintf(stderr, "strata: no files match '%s'\n", in.c_str());
            status = 1;
        }
        files.insert(files.end(), e.begin(), e.end());
    }

    Options opt;
    opt.decodeCodec = a.codec;
    opt.frameIndex = a.index;
    ReportOptions ro;
    ro.includeTree = a.tree;
    ro.maxDepth = a.depth;
    ro.expandLazy = a.expandAll;
    ro.includeCodec = a.codec;
    const bool json = a.format == cli::OutFormat::Json;

    std::error_code ec;
    const bool toDir = !a.output.empty() &&
                       (fs::is_directory(u8path(a.output), ec) || a.output.back() == '/' || a.output.back() == '\\');
    if (toDir) fs::create_directories(u8path(a.output), ec);

    std::string combined;
    int okCount = 0;
    bool thresholdHit = false;
    std::set<std::string> usedNames;
    for (const auto& file : files) {
        std::unique_ptr<Session> s;
        try {
            s = analyzeFile(file, opt);
        } catch (const std::exception& e) {
            if (!a.quiet) std::fprintf(stderr, "strata: %s: %s\n", file.c_str(), e.what());
            status = 1;
            continue;
        }
        for (const auto& d : s->analysis.diagnostics) {
            if ((a.failOn == cli::FailOn::Warning && d.severity != Severity::Info) ||
                (a.failOn == cli::FailOn::Error && d.severity == Severity::Error))
                thresholdHit = true;
        }
        std::string rep = json ? toJson(s->analysis, ro) : toText(s->analysis, ro);
        if (toDir) {
            std::string stem = u8str(u8path(file).filename());
            std::string name = stem + (json ? ".json" : ".txt");
            for (int n = 2; usedNames.contains(name); ++n)
                name = stem + "-" + std::to_string(n) + (json ? ".json" : ".txt");
            usedNames.insert(name);
            if (!writeFile(u8path(a.output) / u8path(name), rep)) {
                if (!a.quiet) std::fprintf(stderr, "strata: cannot write %s\n", name.c_str());
                status = 1;
            }
            continue;
        }
        if (json) {
            if (files.size() > 1) {
                // Indent each object one level so the array stays readable.
                std::string ind = "  ";
                for (char c : rep) {
                    ind += c;
                    if (c == '\n') ind += "  ";
                }
                combined += (okCount ? ",\n" : "[\n") + ind;
            } else {
                combined += rep;
            }
        } else {
            if (files.size() > 1)
                combined += std::format("{}==== {} ====\n", okCount ? "\n" : "", file);
            combined += rep;
        }
        ++okCount;
    }
    if (!toDir) {
        if (json && files.size() > 1) combined += okCount ? "\n]" : "[]";
        if (json) combined += '\n';
        if (a.output.empty()) {
            std::fwrite(combined.data(), 1, combined.size(), stdout);
            std::fflush(stdout);
        } else if (!writeFile(u8path(a.output), combined)) {
            if (!a.quiet) std::fprintf(stderr, "strata: cannot write %s\n", a.output.c_str());
            status = 1;
        }
    }
    if (status != 0) return status;
    return thresholdHit ? 3 : 0;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, s.data(), n, nullptr, nullptr);
        args.push_back(std::move(s));
    }
    return run(args);
}
#else
int main(int argc, char** argv) { return run(std::vector<std::string>(argv + 1, argv + argc)); }
#endif
