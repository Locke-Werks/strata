#include "diag_rules.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <optional>
#include <set>
#include <string>

#include "strata/pipeline.hpp"

namespace strata::diag {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::optional<int64_t> asInt(const FieldValue& v) {
    if (auto p = std::get_if<int64_t>(&v)) return *p;
    if (auto p = std::get_if<uint64_t>(&v)) return static_cast<int64_t>(*p);
    if (auto p = std::get_if<double>(&v)) return static_cast<int64_t>(*p);
    if (auto p = std::get_if<bool>(&v)) return *p ? 1 : 0;
    if (auto p = std::get_if<std::string>(&v)) {
        int64_t x = 0;
        auto [end, ec] = std::from_chars(p->data(), p->data() + p->size(), x);
        if (ec == std::errc{}) return x;
    }
    return std::nullopt;
}

std::optional<int64_t> fieldInt(const Node& n, std::string_view name) {
    auto* f = n.findField(name);
    return f ? asInt(f->value) : std::nullopt;
}

bool isTrue(const FieldValue& v) {
    if (auto p = std::get_if<std::string>(&v)) return lower(*p) == "true" || *p == "1";
    auto i = asInt(v);
    return i && *i != 0;
}

// Payload containers whose children are media data; expanding them would
// touch the bulk of a huge file for nothing a diagnostic needs.
bool isPayload(const Node& n) { return n.name == "mdat" || n.name == "movi" || n.name == "Cluster"; }

Node* findDesc(Node& n, std::string_view name, int depth) {
    if (depth <= 0 || isPayload(n)) return nullptr;
    n.ensureExpanded();
    for (auto& c : n.children)
        if (c->name == name) return c.get();
    for (auto& c : n.children)
        if (auto* hit = findDesc(*c, name, depth - 1)) return hit;
    return nullptr;
}

Node* topLevel(Analysis& a, std::string_view name) {
    if (!a.root) return nullptr;
    for (auto& c : a.root->children)
        if (c->name == name) return c.get();
    return nullptr;
}

std::string desc(const Stream& s) { return std::format("stream #{} ({}, id {})", s.index, toString(s.kind), s.id); }

std::string secs(double s) { return std::format("{:.3f} s", s); }

void emit(Analysis& a, std::string_view id, Severity sev, std::string title, std::string why,
          std::vector<std::string> evidence, Node* at = nullptr, int stream = -1, std::optional<ByteRange> range = {}) {
    if (alreadyReported(a, id, stream, at)) return;
    Diagnostic d;
    d.id = std::string(id);
    d.severity = sev;
    d.title = std::move(title);
    d.explanation = std::move(why);
    d.evidence = std::move(evidence);
    d.stream = stream;
    d.range = range;
    a.addDiagnostic(std::move(d), at);
}

Node* nodeOf(Stream& s) { return s.node; }

// ---- rules ---------------------------------------------------------------

void moovAtEnd(const ByteSource&, Analysis& a) {
    if (a.format != "isobmff" || !a.root) return;
    Node* moov = topLevel(a, "moov");
    Node* mdat = topLevel(a, "mdat");
    if (!moov || !mdat || topLevel(a, "moof")) return;
    if (moov->range.offset < mdat->range.offset) return;
    emit(a, "moov-at-end", Severity::Warning, "Movie header (moov) is stored after the media data",
         "A player needs moov to know where any sample is. Over a progressive download it cannot start until the "
         "whole mdat has arrived, so playback waits for the full file. Re-muxing with fast start (moov first) fixes it.",
         {std::format("moov at offset {} ({} bytes)", moov->range.offset, moov->range.size),
          std::format("mdat at offset {} ({} bytes)", mdat->range.offset, mdat->range.size)},
         moov);
}

void noSeekIndex(const ByteSource&, Analysis& a) {
    if (!a.root) return;
    if (a.format == "isobmff") {
        if (topLevel(a, "moof")) return;  // fragmented files seek through sidx/tfra
        static const std::set<std::string> intraOnly{"mjpeg", "png", "prores", "rawvideo", "dnxhd", "v210",
                                                     "jpeg2000", "jpeg", "bmp", "qtrle", "gif"};
        for (auto& s : a.streams) {
            if (s.kind != StreamKind::Video || !s.node || intraOnly.contains(lower(s.codec))) continue;
            if (s.samples.size() == 1 || s.sampleCount == 1u) continue;
            if (findDesc(*s.node, "stss", 6)) continue;
            emit(a, "no-seek-index", Severity::Warning, "Video track has no sync sample table (stss)",
                 "Without stss every frame is claimed to be a sync sample. For an inter-coded codec that is false, so a "
                 "player seeking to an arbitrary frame decodes garbage until the next real keyframe, and editors may "
                 "cut on frames that cannot be decoded alone.",
                 {std::format("{} codec '{}' has no stss under {}", desc(s), s.codec, s.node->path())}, s.node, s.index);
        }
    } else if (a.format == "matroska") {
        Node* seg = topLevel(a, "Segment");
        if (!seg) return;
        seg->ensureExpanded();
        bool hasCues = std::ranges::any_of(seg->children, [](const auto& c) { return c->name == "Cues"; });
        if (hasCues) return;
        emit(a, "no-seek-index", Severity::Warning, "Matroska file has no Cues element",
             "Cues are the seek index. Without them a player must scan Clusters linearly to seek, which is slow on "
             "local files and very slow or impossible over a network stream.",
             {"no Cues child under Segment"}, seg);
    } else if (a.format == "riff") {
        bool avi = a.formatDetail.find("AVI") != std::string::npos;
        for (auto& c : a.root->children)
            if (auto* f = c->findField("form_type"); f && displayOf(f->value).starts_with("AVI")) avi = true;
        if (!avi) return;
        if (findDesc(*a.root, "idx1", 4) || findDesc(*a.root, "indx", 5)) return;
        emit(a, "no-seek-index", Severity::Warning, "AVI file has no index (idx1 or indx)",
             "Players use the index to find frames and keyframes. Without one they must rebuild it by reading the "
             "whole movi list before seeking, or refuse to seek at all.",
             {"no idx1 chunk and no OpenDML indx chunk found"}, a.root->children.empty() ? nullptr : a.root->children.front().get());
    } else if (a.format == "flac") {
        if (findDesc(*a.root, "SEEKTABLE", 3)) return;
        emit(a, "no-seek-index", Severity::Info, "FLAC file has no SEEKTABLE",
             "Seeking still works by bisecting frames, but each seek costs extra reads; on network streams that is "
             "noticeable latency.",
             {"no SEEKTABLE metadata block"});
    }
}

void durationMismatch(const ByteSource&, Analysis& a) {
    if (!a.containerDurationSec || *a.containerDurationSec <= 0) return;
    double c = *a.containerDurationSec;
    double tol = std::max(0.5, c * 0.02);
    for (auto& s : a.streams) {
        if ((s.kind != StreamKind::Video && s.kind != StreamKind::Audio) || !s.durationSec) continue;
        double diff = std::abs(*s.durationSec - c);
        if (diff <= tol) continue;
        emit(a, "duration-mismatch", Severity::Warning, "Stream duration disagrees with the container duration",
             "Players size the seek bar from the container duration and editors trust per-stream durations. When they "
             "disagree, playback can stop early, show a frozen tail, or drift out of sync near the end.",
             {std::format("container duration {}", secs(c)), std::format("{} duration {}", desc(s), secs(*s.durationSec)),
              std::format("difference {} exceeds tolerance {}", secs(diff), secs(tol))},
             nodeOf(s), s.index);
    }
}

void vfrClaimedCfr(const ByteSource&, Analysis& a) {
    for (auto& s : a.streams) {
        if (s.kind != StreamKind::Video || s.samples.size() < 10 || s.timescale == 0) continue;
        std::string claim;
        if (s.frameRate) claim = std::format("declared frame rate {:.3f} fps", *s.frameRate);
        for (const auto& f : s.codecParams)
            if ((f.name == "fixed_frame_rate_flag" || f.name == "fixed_frame_rate") && isTrue(f.value))
                claim = std::format("codec parameter {} = 1", f.name);
        if (claim.empty()) continue;

        std::vector<int64_t> dts;
        dts.reserve(s.samples.size());
        for (const auto& x : s.samples) dts.push_back(x.dts);
        std::ranges::sort(dts);
        std::vector<int64_t> d;
        for (size_t i = 1; i < dts.size(); ++i) d.push_back(dts[i] - dts[i - 1]);
        auto sorted = d;
        std::ranges::sort(sorted);
        int64_t med = sorted[sorted.size() / 2];
        if (med <= 0) continue;
        int64_t tol = std::max<int64_t>(1, med / 10);
        size_t deviant = static_cast<size_t>(std::ranges::count_if(d, [&](int64_t x) { return std::abs(x - med) > tol; }));
        if (deviant < 2 || deviant * 50 < d.size()) continue;
        auto ms = [&](int64_t t) { return static_cast<double>(t) * 1000.0 / static_cast<double>(s.timescale); };
        emit(a, "vfr-claimed-cfr", Severity::Warning, "Frame timing varies although the stream claims a constant rate",
             "Editors and transcoders that trust the declared rate will place frames on a fixed grid, dropping or "
             "duplicating frames and drifting audio sync. Conform to CFR or treat the stream as VFR.",
             {claim,
              std::format("frame interval median {:.3f} ms, min {:.3f} ms, max {:.3f} ms", ms(med), ms(sorted.front()),
                          ms(sorted.back())),
              std::format("{} of {} intervals deviate more than 10% from the median", deviant, d.size())},
             nodeOf(s), s.index);
    }
}

void editListShift(const ByteSource&, Analysis& a) {
    if (a.format != "isobmff") return;
    Node* moov = topLevel(a, "moov");
    if (!moov) return;
    moov->ensureExpanded();
    std::optional<int64_t> movieScale;
    if (Node* mvhd = findDesc(*moov, "mvhd", 1)) movieScale = fieldInt(*mvhd, "timescale");
    for (auto& trak : moov->children) {
        if (trak->name != "trak") continue;
        Node* elst = findDesc(*trak, "elst", 2);
        if (!elst) continue;
        auto count = fieldInt(*elst, "entry_count").value_or(0);
        if (count <= 0) continue;
        Stream* st = nullptr;
        for (auto& s : a.streams)
            if (s.node == trak.get()) st = &s;
        std::vector<std::string> ev{std::format("{} edit(s) in {}", count, elst->path())};
        bool empty = false;
        std::optional<int64_t> firstMedia;
        for (int64_t i = 0; i < std::min<int64_t>(count, 64); ++i) {
            auto mt = fieldInt(*elst, std::format("media_time[{}]", i));
            auto sd = fieldInt(*elst, std::format("segment_duration[{}]", i));
            if (!mt) continue;
            if (*mt == -1 || *mt == 0xFFFFFFFFll) {
                empty = true;
                std::string len = sd && movieScale && *movieScale > 0
                                      ? secs(static_cast<double>(*sd) / static_cast<double>(*movieScale))
                                      : std::format("{} movie ticks", sd.value_or(0));
                ev.push_back(std::format("entry {} is an empty edit lasting {}", i, len));
                continue;
            }
            if (!firstMedia) firstMedia = *mt;
            if (*mt > 0) {
                std::string at = st && st->timescale > 0
                                     ? secs(static_cast<double>(*mt) / static_cast<double>(st->timescale))
                                     : std::format("{} media ticks", *mt);
                ev.push_back(std::format("entry {} starts media at {} (media_time {})", i, at, *mt));
            }
        }
        bool shifted = firstMedia && *firstMedia > 0;
        if (!empty && !shifted && count <= 1) continue;
        Severity sev = (empty || count > 1) ? Severity::Warning : Severity::Info;
        emit(a, "edit-list-shift", sev, "Edit list shifts or trims the track timeline",
             "Players apply the edit list, so playback is correct there, but editors and tools that ignore elst see "
             "the raw media timeline: audio and video appear offset, priming samples or leading frames show up, and "
             "cuts land at the wrong time.",
             std::move(ev), elst, st ? st->index : -1);
    }
}

// Reports the deepest damaged nodes only, so one short box does not flood
// the list with every ancestor whose range now runs past the end.
bool scanTruncated(Analysis& a, Node& n, int& budget) {
    bool childBad = false;
    for (auto& c : n.children)
        if (scanTruncated(a, *c, budget)) childBad = true;
    bool bad = n.truncated || (n.parent && n.range.end() > a.fileSize);
    if (!bad) return childBad;
    if (!childBad && budget > 0) {
        --budget;
        std::vector<std::string> ev{std::format("{} '{}' at {} declares {} bytes", n.kind, n.name, n.range.offset, n.range.size)};
        if (n.range.end() > a.fileSize)
            ev.push_back(std::format("ends at {} but the file is {} bytes", n.range.end(), a.fileSize));
        if (n.truncated) ev.push_back("parser marked the node truncated");
        emit(a, "truncated-data", Severity::Error, "Structure runs past the available data",
             "The file was cut short or a size field is corrupt. Whatever lived past the end is missing, so players "
             "may stop early or fail to open the file, and indexes that point there are unusable.",
             std::move(ev), &n);
    }
    return true;
}

void truncatedData(const ByteSource&, Analysis& a) {
    if (a.root) {
        int budget = 20;
        scanTruncated(a, *a.root, budget);
    }
    for (auto& s : a.streams) {
        size_t past = 0;
        uint64_t first = 0;
        for (const auto& x : s.samples)
            if (x.offset + x.size > a.fileSize) {
                if (past++ == 0) first = x.offset;
            }
        if (past == 0) continue;
        emit(a, "truncated-data", Severity::Error, "Sample index points past the end of the file",
             "These samples are listed but their bytes are missing, so decoding stops or glitches at that point; a "
             "player may hang waiting for data that will never arrive.",
             {std::format("{}: {} of {} samples end past the file size {}", desc(s), past, s.samples.size(), a.fileSize),
              std::format("first such sample at offset {}", first)},
             nodeOf(s), s.index);
    }
}

void trailingPadding(const ByteSource& src, Analysis& a) {
    if (!a.root || a.root->children.empty()) return;
    uint64_t end = 0;
    for (auto& c : a.root->children) end = std::max(end, c->range.end());
    if (end >= a.fileSize) return;
    uint64_t extra = a.fileSize - end;
    auto probe = src.view(end, std::min<uint64_t>(extra, 64 * 1024));
    bool zeros = std::ranges::all_of(probe, [](uint8_t b) { return b == 0; });
    std::vector<std::string> ev{std::format("{} bytes after the last structure, which ends at {}", extra, end)};
    if (zeros)
        ev.push_back(std::format("the first {} of them are all zero", probe.size()));
    else
        ev.push_back(std::format("they begin {}", hexString(probe, 16)));
    emit(a, "trailing-padding", zeros ? Severity::Info : Severity::Warning,
         zeros ? "Zero padding after the last structure" : "Unknown data after the last structure",
         zeros ? "Usually harmless pre-allocation or a writer that reserved space; it wastes bytes and can confuse "
                 "tools that expect the file to end at the last element."
               : "Bytes no parser understands follow the content: an appended file, a partial rewrite, or hidden data. "
                 "Strict tools may reject the file and concatenation tools may carry it along.",
         std::move(ev), nullptr, -1, ByteRange{end, extra});
}

void avStartOffset(const ByteSource&, Analysis& a) {
    const Stream* v = nullptr;
    for (const auto& s : a.streams)
        if (s.kind == StreamKind::Video && s.startSec) { v = &s; break; }
    if (!v) return;
    for (auto& s : a.streams) {
        if (s.kind != StreamKind::Audio || !s.startSec) continue;
        double diff = *s.startSec - *v->startSec;
        if (std::abs(diff) <= 0.1) continue;
        emit(a, "audio-video-start-offset", Severity::Warning, "Audio and video start at different times",
             "Players honouring the timestamps stay in sync, but editors and players that line streams up at zero "
             "play them offset by this amount, and some players show silence or a frozen frame at the start.",
             {std::format("video {} starts at {}", desc(*v), secs(*v->startSec)),
              std::format("audio {} starts at {}", desc(s), secs(*s.startSec)),
              std::format("audio is {} {} video", secs(std::abs(diff)), diff > 0 ? "after" : "before")},
             nodeOf(s), s.index);
    }
}

void missingLanguage(const ByteSource&, Analysis& a) {
    for (auto& s : a.streams) {
        if (s.kind != StreamKind::Audio && s.kind != StreamKind::Subtitle) continue;
        auto l = lower(s.language);
        if (!l.empty() && l != "und") continue;
        emit(a, "missing-language", Severity::Info, "Track has no language",
             "Players pick audio and subtitles by the viewer's language preference; an untagged track is never "
             "chosen automatically and shows up as 'Unknown' in track menus.",
             {std::format("{} language is {}", desc(s), s.language.empty() ? "empty" : "'" + s.language + "'")},
             nodeOf(s), s.index);
    }
}

void defaultFlagConflict(const ByteSource&, Analysis& a) {
    for (StreamKind k : {StreamKind::Video, StreamKind::Audio, StreamKind::Subtitle}) {
        std::vector<Stream*> defs;
        for (auto& s : a.streams)
            if (s.kind == k && s.isDefault) defs.push_back(&s);
        if (defs.size() < 2) continue;
        std::vector<std::string> ev;
        for (auto* s : defs) ev.push_back(std::format("{} has the default flag", desc(*s)));
        emit(a, "default-flag-conflict", Severity::Warning,
             std::format("Several {} tracks are marked default", toString(k)),
             "A player can start only one. Which one wins depends on the player, so different players open the file "
             "with different tracks.",
             std::move(ev), nodeOf(*defs[1]), defs[1]->index);
    }
}

}  // namespace

bool alreadyReported(const Analysis& a, std::string_view id, int stream, const Node* at) {
    return std::ranges::any_of(a.diagnostics, [&](const Diagnostic& d) {
        if (d.id != id) return false;
        if (stream >= 0) return d.stream == stream;
        if (at) return d.range && d.range->offset == at->range.offset && d.range->size == at->range.size;
        return d.stream < 0;
    });
}

const std::vector<Rule>& rules() {
    static const std::vector<Rule> r{
        {"moov-at-end", moovAtEnd},
        {"no-seek-index", noSeekIndex},
        {"duration-mismatch", durationMismatch},
        {"vfr-claimed-cfr", vfrClaimedCfr},
        {"edit-list-shift", editListShift},
        {"truncated-data", truncatedData},
        {"trailing-padding", trailingPadding},
        {"audio-video-start-offset", avStartOffset},
        {"missing-language", missingLanguage},
        {"default-flag-conflict", defaultFlagConflict},
    };
    return r;
}

}  // namespace strata::diag

namespace strata {

void runDiagnostics(const ByteSource& src, Analysis& a) {
    for (const auto& r : diag::rules()) r.run(src, a);
}

}  // namespace strata
