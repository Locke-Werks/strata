#include "strata/report.hpp"

#include <algorithm>
#include <cstdio>
#include <format>
#include <map>

#include <nlohmann/json.hpp>

namespace strata {
namespace {

using nlohmann::ordered_json;

ordered_json rangeJson(const std::optional<ByteRange>& r) {
    if (!r) return nullptr;
    return {{"offset", r->offset}, {"size", r->size}};
}

ordered_json valueJson(const FieldValue& v) {
    return std::visit(
        [](const auto& x) -> ordered_json {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::monostate>) return nullptr;
            else return x;
        },
        v);
}

ordered_json fieldJson(const Field& f) {
    ordered_json j{{"name", f.name}, {"value", valueJson(f.value)}, {"display", f.display},
                   {"range", rangeJson(f.range)}};
    if (!f.note.empty()) j["note"] = f.note;
    return j;
}

template <class T>
ordered_json opt(const std::optional<T>& v) {
    if (!v) return nullptr;
    return *v;
}

// Diagnostics only know their stream, so the owning node path is recovered by
// walking what is already parsed. Lazy subtrees are not forced open for this.
void collectDiagPaths(const Node& n, std::map<int, std::string>& out) {
    for (int d : n.diagnostics) out.try_emplace(d, n.path());
    for (const auto& c : n.children) collectDiagPaths(*c, out);
}

ordered_json streamJson(const Stream& s, const ReportOptions& o) {
    ordered_json j;
    j["index"] = s.index;
    j["id"] = s.id;
    j["kind"] = toString(s.kind);
    j["codec"] = s.codec;
    j["codec_tag"] = s.codecTag;
    j["handler"] = s.handler;
    j["language"] = s.language;
    j["name"] = s.name;
    j["flags"] = {{"default", s.isDefault},          {"forced", s.isForced},
                  {"enabled", s.isEnabled},          {"hearing_impaired", s.hearingImpaired},
                  {"visual_impaired", s.visualImpaired}, {"commentary", s.commentary},
                  {"original", s.original}};
    j["timescale"] = s.timescale;
    j["duration"] = opt(s.durationSec);
    j["start"] = opt(s.startSec);
    j["sample_count"] = opt(s.sampleCount);
    j["width"] = opt(s.width);
    j["height"] = opt(s.height);
    j["frame_rate"] = opt(s.frameRate);
    j["sample_rate"] = opt(s.sampleRate);
    j["channels"] = opt(s.channels);
    j["bits_per_sample"] = opt(s.bitsPerSample);
    j["channel_layout"] = s.channelLayout;
    j["codec_config"] = rangeJson(s.codecConfig);
    auto refs = ordered_json::array();
    for (const auto& r : s.refs)
        refs.push_back({{"type", r.type}, {"target", r.target}, {"target_id", r.targetId}});
    j["refs"] = std::move(refs);
    j["node_path"] = s.node ? ordered_json(s.node->path()) : ordered_json(nullptr);
    if (o.includeCodec) {
        auto cp = ordered_json::array();
        for (const auto& f : s.codecParams) cp.push_back(fieldJson(f));
        j["codec_params"] = std::move(cp);
    }
    ordered_json sum{{"count", s.samples.size()}};
    if (!s.samples.empty()) {
        sum["first_dts"] = s.samples.front().dts;
        sum["last_dts"] = s.samples.back().dts;
        sum["keyframes"] = std::count_if(s.samples.begin(), s.samples.end(),
                                         [](const Stream::Sample& x) { return x.key; });
    } else {
        sum["first_dts"] = nullptr;
        sum["last_dts"] = nullptr;
        sum["keyframes"] = 0;
    }
    j["samples_summary"] = std::move(sum);
    if (o.includeSamples) {
        auto arr = ordered_json::array();
        for (const auto& x : s.samples)
            arr.push_back({{"offset", x.offset}, {"size", x.size}, {"dts", x.dts}, {"pts", x.pts},
                           {"key", x.key}});
        j["samples"] = std::move(arr);
    }
    ordered_json tags = ordered_json::object();
    for (const auto& [k, v] : s.tags) tags[k] = v;
    j["tags"] = std::move(tags);
    return j;
}

ordered_json nodeJson(Node& n, const ReportOptions& o, int depth) {
    if (o.expandLazy) n.ensureExpanded();
    ordered_json j;
    j["kind"] = n.kind;
    j["name"] = n.name;
    j["label"] = n.label;
    j["path"] = n.path();
    j["offset"] = n.range.offset;
    j["size"] = n.range.size;
    j["header_size"] = n.headerSize;
    j["truncated"] = n.truncated;
    if (o.includeFields) {
        auto fs = ordered_json::array();
        for (const auto& f : n.fields) fs.push_back(fieldJson(f));
        j["fields"] = std::move(fs);
    }
    j["diagnostics"] = n.diagnostics;
    if (!n.expanded) {
        j["lazy"] = true;
        return j;
    }
    if (o.maxDepth >= 0 && depth >= o.maxDepth) {
        if (!n.children.empty()) j["children_omitted"] = n.children.size();
        j["children"] = ordered_json::array();
        return j;
    }
    auto ch = ordered_json::array();
    for (auto& c : n.children) ch.push_back(nodeJson(*c, o, depth + 1));
    j["children"] = std::move(ch);
    return j;
}

ordered_json analysisJson(Analysis& a, const ReportOptions& o) {
    ordered_json j;
    j["schema"] = kReportSchemaVersion;
    j["strata_version"] = STRATA_VERSION;
    j["file"] = {{"path", a.path},
                 {"size", a.fileSize},
                 {"format", a.format},
                 {"format_detail", a.formatDetail},
                 {"duration", opt(a.containerDurationSec)}};
    ordered_json tags = ordered_json::object();
    for (const auto& [k, v] : a.tags) tags[k] = v;
    j["tags"] = std::move(tags);

    auto streams = ordered_json::array();
    for (const auto& s : a.streams) streams.push_back(streamJson(s, o));
    j["streams"] = std::move(streams);

    auto roles = ordered_json::array();
    for (const auto& r : a.roles)
        roles.push_back({{"stream", r.stream},
                         {"role", toString(r.kind)},
                         {"tier", toString(r.tier)},
                         {"confidence", r.confidence},
                         {"rule", r.rule},
                         {"evidence", r.evidence}});
    j["roles"] = std::move(roles);

    std::map<int, std::string> diagPaths;
    if (a.root) collectDiagPaths(*a.root, diagPaths);
    auto diags = ordered_json::array();
    for (int i = 0; i < static_cast<int>(a.diagnostics.size()); ++i) {
        const auto& d = a.diagnostics[static_cast<size_t>(i)];
        auto it = diagPaths.find(i);
        diags.push_back({{"id", d.id},
                         {"severity", toString(d.severity)},
                         {"title", d.title},
                         {"explanation", d.explanation},
                         {"evidence", d.evidence},
                         {"range", rangeJson(d.range)},
                         {"stream", d.stream},
                         {"node_path", it != diagPaths.end() ? ordered_json(it->second)
                                                             : ordered_json(nullptr)}});
    }
    j["diagnostics"] = std::move(diags);

    if (o.includeTree) j["tree"] = a.root ? nodeJson(*a.root, o, 0) : ordered_json(nullptr);
    return j;
}

// ---- text ----

std::string humanSize(uint64_t n) {
    if (n < 1024) return std::format("{} B", n);
    const char* units[] = {"KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(n);
    int u = -1;
    while (v >= 1024.0 && u < 3) { v /= 1024.0; ++u; }
    return std::format("{:.1f} {}", v, units[u]);
}

std::string duration(std::optional<double> s) {
    if (!s) return "-";
    double t = *s;
    int h = static_cast<int>(t / 3600);
    int m = static_cast<int>((t - h * 3600) / 60);
    double sec = t - h * 3600 - m * 60;
    return std::format("{:02}:{:02}:{:06.3f}", h, m, sec);
}

std::string streamDetail(const Stream& s) {
    std::string d;
    auto add = [&](const std::string& x) {
        if (x.empty()) return;
        if (!d.empty()) d += ", ";
        d += x;
    };
    if (s.width && s.height) add(std::format("{}x{}", *s.width, *s.height));
    if (s.frameRate) add(std::format("{:.3f} fps", *s.frameRate));
    if (s.sampleRate) add(std::format("{} Hz", *s.sampleRate));
    if (s.channels) add(std::format("{} ch", *s.channels));
    add(s.channelLayout);
    if (s.bitsPerSample) add(std::format("{} bit", *s.bitsPerSample));
    std::string flags;
    if (s.isDefault) flags += "default ";
    if (s.isForced) flags += "forced ";
    if (!s.isEnabled) flags += "disabled ";
    if (s.hearingImpaired) flags += "sdh ";
    if (s.visualImpaired) flags += "ad ";
    if (s.commentary) flags += "commentary ";
    if (s.original) flags += "original ";
    if (!flags.empty()) { flags.pop_back(); add("[" + flags + "]"); }
    if (!s.name.empty()) add("\"" + s.name + "\"");
    return d;
}

void textNode(std::string& out, Node& n, const ReportOptions& o, int depth) {
    if (o.expandLazy) n.ensureExpanded();
    std::string indent(static_cast<size_t>(depth) * 2, ' ');
    out += std::format("{}{} [{}] @0x{:08x} size {} (header {})", indent, n.name, n.kind,
                       n.range.offset, n.range.size, n.headerSize);
    if (!n.label.empty()) out += "  " + n.label;
    if (n.truncated) out += "  TRUNCATED";
    if (!n.diagnostics.empty()) {
        out += "  diag";
        for (int d : n.diagnostics) out += std::format(" #{}", d);
    }
    if (!n.expanded) out += "  (lazy, not expanded)";
    out += '\n';
    if (o.includeFields) {
        for (const auto& f : n.fields) {
            out += std::format("{}    {} = {}", indent, f.name, f.display);
            if (!f.note.empty()) out += "  (" + f.note + ")";
            out += '\n';
        }
    }
    if (!n.expanded) return;
    if (o.maxDepth >= 0 && depth >= o.maxDepth) {
        if (!n.children.empty())
            out += std::format("{}  ... {} children omitted (depth limit)\n", indent, n.children.size());
        return;
    }
    for (auto& c : n.children) textNode(out, *c, o, depth + 1);
}

}  // namespace

std::string toJson(Analysis& a, const ReportOptions& opt) { return analysisJson(a, opt).dump(2); }

std::string toText(Analysis& a, const ReportOptions& o) {
    std::string out;
    out += std::format("File:      {}\n", a.path);
    out += std::format("Size:      {} ({} bytes)\n", humanSize(a.fileSize), a.fileSize);
    out += std::format("Format:    {}{}\n", a.format, a.formatDetail.empty() ? "" : " (" + a.formatDetail + ")");
    out += std::format("Duration:  {}\n", duration(a.containerDurationSec));
    for (const auto& [k, v] : a.tags) out += std::format("Tag:       {} = {}\n", k, v);

    out += std::format("\nStreams ({})\n", a.streams.size());
    if (!a.streams.empty()) {
        out += std::format("  {:<3} {:<6} {:<10} {:<12} {:<6} {:<12} {}\n", "#", "id", "kind", "codec",
                           "lang", "duration", "details");
        for (const auto& s : a.streams) {
            out += std::format("  {:<3} {:<6} {:<10} {:<12} {:<6} {:<12} {}\n", s.index, s.id,
                               toString(s.kind), s.codec.empty() ? s.codecTag : s.codec,
                               s.language.empty() ? "-" : s.language, duration(s.durationSec),
                               streamDetail(s));
            if (o.includeCodec)
                for (const auto& f : s.codecParams)
                    out += std::format("        {} = {}\n", f.name, f.display);
        }
    }

    out += "\nRoles\n";
    if (a.roles.empty()) out += "  (none)\n";
    for (auto tier : {RoleTier::Declared, RoleTier::Inferred}) {
        bool any = false;
        for (const auto& r : a.roles) {
            if (r.tier != tier) continue;
            if (!any) {
                out += tier == RoleTier::Declared ? "  Declared (stated by the file):\n"
                                                  : "  Inferred (Strata's reading, not stated by the file):\n";
                any = true;
            }
            out += std::format("    stream {}: {}", r.stream, toString(r.kind));
            if (tier == RoleTier::Inferred) {
                out += std::format(" (confidence {:.2f}, rule {})", r.confidence, r.rule);
                std::string ev;
                for (const auto& e : r.evidence) ev += (ev.empty() ? "" : "; ") + e;
                out += "\n      evidence: " + (ev.empty() ? std::string("none recorded") : ev);
            } else if (!r.rule.empty()) {
                out += std::format(" (rule {})", r.rule);
            }
            out += '\n';
        }
    }

    out += std::format("\nDiagnostics ({})\n", a.diagnostics.size());
    if (a.diagnostics.empty()) out += "  (none)\n";
    for (size_t i = 0; i < a.diagnostics.size(); ++i) {
        const auto& d = a.diagnostics[i];
        out += std::format("  #{} [{}] {}: {}\n", i, toString(d.severity), d.id, d.title);
        if (!d.explanation.empty()) out += "      " + d.explanation + "\n";
        for (const auto& e : d.evidence) out += "      - " + e + "\n";
        if (d.range) out += std::format("      at 0x{:08x}, {} bytes\n", d.range->offset, d.range->size);
        if (d.stream >= 0) out += std::format("      stream {}\n", d.stream);
    }

    if (o.includeTree && a.root) {
        out += "\nStructure\n";
        textNode(out, *a.root, o, 0);
    }
    return out;
}

}  // namespace strata
