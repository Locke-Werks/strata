#include "infer_rules.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <iterator>
#include <optional>
#include <set>
#include <string>

#include "strata/pipeline.hpp"

namespace strata::infer {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string trim(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

// Letters and digits only, lowercased: "Open Sans-Bold" -> "opensansbold".
std::string squash(std::string_view s) {
    std::string out;
    for (char c : s)
        if (std::isalnum(static_cast<unsigned char>(c)))
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Whole-word match so "cc" does not fire inside "accent".
bool hasWord(std::string_view haystackLower, std::string_view word) {
    size_t pos = 0;
    while ((pos = haystackLower.find(word, pos)) != std::string_view::npos) {
        bool leftOk = pos == 0 || !std::isalnum(static_cast<unsigned char>(haystackLower[pos - 1]));
        size_t end = pos + word.size();
        bool rightOk = end >= haystackLower.size() || !std::isalnum(static_cast<unsigned char>(haystackLower[end]));
        if (leftOk && rightOk) return true;
        pos = end;
    }
    return false;
}

std::string tag(const Stream& s, const char* key) {
    auto it = s.tags.find(key);
    return it == s.tags.end() ? std::string{} : it->second;
}

std::string attachmentFileName(const Stream& s) {
    auto f = tag(s, "filename");
    return f.empty() ? s.name : f;
}

std::string attachmentMime(const Stream& s) {
    auto m = tag(s, "mimetype");
    return m.empty() ? s.codecTag : m;
}

uint64_t eventCount(const Stream& s) {
    if (!s.samples.empty()) return s.samples.size();
    return s.sampleCount.value_or(0);
}

Role make(const Stream& s, RoleKind k, RoleTier t, double conf, std::string_view rule, std::vector<std::string> ev) {
    Role r;
    r.stream = s.index;
    r.kind = k;
    r.tier = t;
    r.confidence = t == RoleTier::Declared ? 1.0 : conf;
    r.rule = std::string(rule);
    r.evidence = std::move(ev);
    return r;
}

std::string desc(const Stream& s) { return std::format("stream #{} (id {})", s.index, s.id); }

// Role hints a track title can carry. Shared by the name rule and by rules
// that must not contradict a titled track.
struct NameHint { RoleKind kind; const char* word; };
constexpr NameHint kNameHints[] = {
    {RoleKind::Commentary, "commentary"},
    {RoleKind::Commentary, "director's commentary"},
    {RoleKind::AudioDescription, "audio description"},
    {RoleKind::AudioDescription, "described"},
    {RoleKind::AudioDescription, "descriptive"},
    {RoleKind::SDH, "sdh"},
    {RoleKind::SDH, "cc"},
    {RoleKind::SDH, "hearing impaired"},
    {RoleKind::ForcedSubtitles, "forced"},
    {RoleKind::ForcedSubtitles, "foreign parts"},
};

std::vector<const NameHint*> nameHints(const Stream& s) {
    std::vector<const NameHint*> out;
    auto n = lower(s.name);
    if (n.empty()) return out;
    for (const auto& h : kNameHints)
        if (hasWord(n, h.word)) out.push_back(&h);
    return out;
}

bool isSecondaryAudio(const Stream& s) {
    if (s.commentary || s.visualImpaired) return true;
    for (auto* h : nameHints(s))
        if (h->kind == RoleKind::Commentary || h->kind == RoleKind::AudioDescription) return true;
    return false;
}

bool isThumbnailLike(const Stream& s) {
    static const std::set<std::string> still{"mjpeg", "png", "bmp", "jpeg", "gif", "webp"};
    return s.kind == StreamKind::Video && eventCount(s) == 1 && still.contains(lower(s.codec));
}

// ---- Declared tier -------------------------------------------------------

class DeclaredFlags final : public Rule {
public:
    std::string_view id() const override { return "declared-flags"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        bool firstVideo = true;
        for (const auto& s : a.streams) {
            if (s.isForced && s.kind == StreamKind::Subtitle)
                out.push_back(make(s, RoleKind::ForcedSubtitles, RoleTier::Declared, 1, id(), {"forced flag set (isForced)"}));
            if (s.commentary)
                out.push_back(make(s, RoleKind::Commentary, RoleTier::Declared, 1, id(), {"commentary flag set"}));
            if (s.hearingImpaired && s.kind == StreamKind::Subtitle)
                out.push_back(make(s, RoleKind::SDH, RoleTier::Declared, 1, id(), {"hearing-impaired flag set"}));
            if (s.visualImpaired && s.kind == StreamKind::Audio)
                out.push_back(make(s, RoleKind::AudioDescription, RoleTier::Declared, 1, id(),
                                   {"visual-impaired flag set on an audio track"}));
            if (s.kind == StreamKind::Video && !isThumbnailLike(s)) {
                if (firstVideo && s.isDefault)
                    out.push_back(make(s, RoleKind::MainVideo, RoleTier::Declared, 1, id(),
                                       {"default flag set on the first video track"}));
                firstVideo = false;
            }
        }
        return out;
    }
};

class DeclaredHandler final : public Rule {
public:
    std::string_view id() const override { return "declared-handler"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        for (const auto& s : a.streams) {
            auto h = lower(s.handler), t = lower(s.codecTag);
            if (h == "tmcd" || t == "tmcd")
                out.push_back(make(s, RoleKind::Timecode, RoleTier::Declared, 1, id(),
                                   {std::format("{} type 'tmcd'", h == "tmcd" ? "handler" : "sample entry")}));
            else if (s.kind == StreamKind::Timecode)
                out.push_back(make(s, RoleKind::Timecode, RoleTier::Declared, 1, id(), {"parser classified the track as timecode"}));
            if (h == "chap")
                out.push_back(make(s, RoleKind::Chapters, RoleTier::Declared, 1, id(), {"handler type 'chap'"}));
            else if (s.kind == StreamKind::Chapters)
                out.push_back(make(s, RoleKind::Chapters, RoleTier::Declared, 1, id(), {"parser classified the track as chapters"}));
        }
        return out;
    }
};

class DeclaredFontAttachment final : public Rule {
public:
    std::string_view id() const override { return "declared-font-attachment"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        static const std::set<std::string> mimes{
            "application/x-truetype-font", "application/x-font-ttf", "application/x-font-otf",
            "application/vnd.ms-opentype", "application/x-font", "application/font-sfnt",
            "application/font-woff"};
        static const std::set<std::string> exts{".ttf", ".otf", ".ttc", ".woff", ".woff2", ".fon", ".pfb"};
        std::vector<Role> out;
        for (const auto& s : a.streams) {
            if (s.kind != StreamKind::Attachment) continue;
            auto mime = lower(attachmentMime(s));
            auto file = attachmentFileName(s);
            if (mime.starts_with("font/") || mimes.contains(mime)) {
                out.push_back(make(s, RoleKind::AttachedFont, RoleTier::Declared, 1, id(),
                                   {std::format("attachment MIME type '{}'", attachmentMime(s))}));
                continue;
            }
            auto dot = file.rfind('.');
            if (dot != std::string::npos && exts.contains(lower(file.substr(dot))))
                out.push_back(make(s, RoleKind::AttachedFont, RoleTier::Declared, 1, id(),
                                   {std::format("attachment file name '{}' has a font extension", file)}));
        }
        return out;
    }
};

class DeclaredEnhancementLayer final : public Rule {
public:
    std::string_view id() const override { return "declared-dv-enhancement-layer"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        for (const auto& s : a.streams) {
            if (s.kind != StreamKind::Video) continue;
            std::vector<std::string> ev;
            for (const auto& r : s.refs)
                if (r.type == "vdep")
                    ev.push_back(std::format("track reference 'vdep' to stream #{} (Dolby Vision base layer)", r.target));
            for (const auto& f : s.codecParams)
                if (f.name == "dv_layer" && lower(displayOf(f.value)) == "el")
                    ev.push_back("codec parameter dv_layer = EL");
            if (lower(tag(s, "dv_layer")) == "el") ev.push_back("tag dv_layer = EL");
            if (!ev.empty()) out.push_back(make(s, RoleKind::EnhancementLayer, RoleTier::Declared, 1, id(), std::move(ev)));
        }
        return out;
    }
};

// ---- Inferred tier -------------------------------------------------------

class TrackNameHints final : public Rule {
public:
    std::string_view id() const override { return "track-name"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        for (const auto& s : a.streams) {
            for (auto* h : nameHints(s)) {
                bool fits = (h->kind == RoleKind::Commentary && (s.kind == StreamKind::Audio || s.kind == StreamKind::Subtitle)) ||
                            (h->kind == RoleKind::AudioDescription && s.kind == StreamKind::Audio) ||
                            ((h->kind == RoleKind::SDH || h->kind == RoleKind::ForcedSubtitles) && s.kind == StreamKind::Subtitle);
                if (!fits) continue;
                out.push_back(make(s, h->kind, RoleTier::Inferred, 0.7, id(),
                                   {std::format("track name '{}' contains '{}'", s.name, h->word)}));
            }
        }
        return out;
    }
};

class TimecodeReference final : public Rule {
public:
    std::string_view id() const override { return "timecode-reference"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        for (const auto& v : a.streams) {
            if (v.kind != StreamKind::Video) continue;
            for (const auto& r : v.refs) {
                if (r.type != "tmcd" || r.target < 0 || r.target >= static_cast<int>(a.streams.size())) continue;
                const auto& t = a.streams[static_cast<size_t>(r.target)];
                out.push_back(make(t, RoleKind::Timecode, RoleTier::Inferred, 0.9, id(),
                                   {std::format("video {} references it through track reference 'tmcd'", desc(v))}));
            }
        }
        return out;
    }
};

// Reads Fontname out of every Style line of an ASS/SSA script header.
std::vector<std::string> assFontNames(std::string_view text) {
    std::vector<std::string> fonts;
    bool inStyles = false;
    int fontIdx = 1;  // ASS default column order: Name, Fontname, ...
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        auto line = trim(text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos));
        pos = nl == std::string_view::npos ? text.size() : nl + 1;
        if (line.starts_with("[")) {
            auto l = lower(line);
            inStyles = l.find("styles]") != std::string::npos;
            continue;
        }
        if (!inStyles) continue;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        auto key = lower(trim(std::string_view(line).substr(0, colon)));
        auto rest = std::string_view(line).substr(colon + 1);
        std::vector<std::string> cols;
        size_t c = 0;
        while (c <= rest.size()) {
            size_t comma = rest.find(',', c);
            cols.push_back(trim(rest.substr(c, comma == std::string_view::npos ? std::string_view::npos : comma - c)));
            if (comma == std::string_view::npos) break;
            c = comma + 1;
        }
        if (key == "format") {
            for (size_t i = 0; i < cols.size(); ++i)
                if (lower(cols[i]) == "fontname") fontIdx = static_cast<int>(i);
        } else if (key == "style" && fontIdx < static_cast<int>(cols.size())) {
            auto f = cols[static_cast<size_t>(fontIdx)];
            if (f.starts_with("@")) f.erase(0, 1);  // vertical-text variant of the same face
            if (!f.empty() && std::ranges::find(fonts, f) == fonts.end()) fonts.push_back(f);
        }
    }
    return fonts;
}

class AssFontReference final : public Rule {
public:
    std::string_view id() const override { return "ass-font-reference"; }
    std::vector<Role> apply(const ByteSource& src, const Analysis& a) const override {
        std::vector<Role> out;
        std::vector<const Stream*> attachments;
        for (const auto& s : a.streams)
            if (s.kind == StreamKind::Attachment) attachments.push_back(&s);
        if (attachments.empty()) return out;
        for (const auto& sub : a.streams) {
            auto c = lower(sub.codec);
            if (sub.kind != StreamKind::Subtitle || (c != "ass" && c != "ssa") || !sub.codecConfig) continue;
            // Script headers are small; the cap keeps a corrupt size from mapping gigabytes.
            auto bytes = src.view(sub.codecConfig->offset, std::min<uint64_t>(sub.codecConfig->size, 1 << 20));
            std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            for (const auto& font : assFontNames(text)) {
                auto key = squash(font);
                if (key.empty()) continue;
                for (const auto* at : attachments) {
                    auto file = attachmentFileName(*at);
                    auto dot = file.rfind('.');
                    auto stem = squash(dot == std::string::npos ? file : file.substr(0, dot));
                    if (stem.empty() || !(stem == key || stem.starts_with(key))) continue;
                    out.push_back(make(*at, RoleKind::AttachedFont, RoleTier::Inferred, 0.8, id(),
                                       {std::format("ASS style in subtitle {} uses font '{}', matching attachment '{}'",
                                                    desc(sub), font, file)}));
                }
            }
        }
        return out;
    }
};

class OrphanDisabled final : public Rule {
public:
    std::string_view id() const override { return "orphan-disabled"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::set<int> referenced;
        for (const auto& s : a.streams)
            for (const auto& r : s.refs) referenced.insert(r.target);
        std::vector<Role> out;
        for (const auto& s : a.streams) {
            if (s.isEnabled || referenced.contains(s.index) || s.kind == StreamKind::Attachment) continue;
            out.push_back(make(s, RoleKind::Unknown, RoleTier::Inferred, 0.5, id(),
                               {"track is disabled (enabled flag clear)",
                                "no other track references it",
                                "players will skip it; likely an auxiliary or leftover track"}));
        }
        return out;
    }
};

std::optional<double> runtimeOf(const Analysis& a) {
    if (a.containerDurationSec && *a.containerDurationSec > 0) return a.containerDurationSec;
    std::optional<double> best;
    for (const auto& s : a.streams)
        if ((s.kind == StreamKind::Video || s.kind == StreamKind::Audio) && s.durationSec)
            best = std::max(best.value_or(0.0), *s.durationSec);
    return best;
}

class SubtitleDensity final : public Rule {
public:
    std::string_view id() const override { return "subtitle-density"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        auto runtime = runtimeOf(a);
        for (const auto& s : a.streams) {
            if (s.kind != StreamKind::Subtitle) continue;
            uint64_t n = eventCount(s);
            if (n == 0) continue;

            // A sibling of the same language is the strongest yardstick: a
            // forced track is the subset of the full one shown to everybody.
            const Stream* sibling = nullptr;
            for (const auto& o : a.streams)
                if (&o != &s && o.kind == StreamKind::Subtitle && !s.language.empty() && o.language == s.language &&
                    eventCount(o) > (sibling ? eventCount(*sibling) : 0))
                    sibling = &o;
            if (sibling && eventCount(*sibling) >= 20 && n * 4 <= eventCount(*sibling)) {
                out.push_back(make(s, RoleKind::ForcedSubtitles, RoleTier::Inferred, 0.75, id(),
                                   {std::format("{} events against {} in sibling {} of the same language '{}'", n,
                                                eventCount(*sibling), desc(*sibling), s.language)}));
                continue;
            }
            if (!runtime || *runtime <= 0) continue;

            double covered = coverageSec(s, n);
            double frac = covered / *runtime;
            double perMin = static_cast<double>(n) / (*runtime / 60.0);
            if (frac < 0.15 && perMin < 3.0) {
                out.push_back(make(s, RoleKind::ForcedSubtitles, RoleTier::Inferred, 0.55, id(),
                                   {std::format("{} events cover about {:.0f}% of the {:.0f} s runtime", n, frac * 100, *runtime),
                                    std::format("{:.1f} events per minute; dialogue tracks usually exceed 5", perMin)}));
            } else if (perMin >= 4.0 || frac >= 0.3) {
                out.push_back(make(s, RoleKind::FullSubtitles, RoleTier::Inferred, 0.5, id(),
                                   {std::format("{} events, {:.1f} per minute, covering about {:.0f}% of the runtime", n,
                                                perMin, frac * 100)}));
            }
        }
        return out;
    }

private:
    // Cue end times are not in the sample index, so each cue is assumed to
    // last until the next one, capped at a typical maximum on-screen time.
    static double coverageSec(const Stream& s, uint64_t n) {
        constexpr double kCap = 6.0, kTypical = 3.0;
        if (s.samples.empty() || s.timescale == 0) return static_cast<double>(n) * kTypical;
        std::vector<int64_t> t;
        t.reserve(s.samples.size());
        for (const auto& x : s.samples) t.push_back(x.pts);
        std::ranges::sort(t);
        double sum = 0;
        for (size_t i = 0; i < t.size(); ++i) {
            double d = i + 1 < t.size() ? static_cast<double>(t[i + 1] - t[i]) / static_cast<double>(s.timescale) : kTypical;
            sum += std::clamp(d, 0.0, kCap);
        }
        return sum;
    }
};

class VideoLayout final : public Rule {
public:
    std::string_view id() const override { return "video-layout"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        const Stream* main = nullptr;
        for (const auto& s : a.streams) {
            if (s.kind != StreamKind::Video) continue;
            if (isThumbnailLike(s)) {
                out.push_back(make(s, RoleKind::Thumbnail, RoleTier::Inferred, 0.85, id(),
                                   {std::format("single-frame video track (sample count 1) in still-image codec '{}'", s.codec)}));
                continue;
            }
            if (!main) {
                main = &s;
                if (!s.isDefault)
                    out.push_back(make(s, RoleKind::MainVideo, RoleTier::Inferred, 0.6, id(),
                                       {"first moving-picture video track", "no video track carries a default flag"}));
                continue;
            }
            bool layer = std::ranges::any_of(s.refs, [](const StreamRef& r) { return r.type == "vdep"; });
            if (layer || s.isDefault) continue;
            if (s.width && s.height && s.width == main->width && s.height == main->height)
                out.push_back(make(s, RoleKind::AlternateAngle, RoleTier::Inferred, 0.5, id(),
                                   {std::format("second video track with the same resolution {}x{} as main {}", *s.width,
                                                *s.height, desc(*main)),
                                    "default flag not set"}));
        }
        return out;
    }
};

class AudioLayout final : public Rule {
public:
    std::string_view id() const override { return "audio-layout"; }
    std::vector<Role> apply(const ByteSource&, const Analysis& a) const override {
        std::vector<Role> out;
        const Stream* main = nullptr;
        for (const auto& s : a.streams)
            if (s.kind == StreamKind::Audio && !isSecondaryAudio(s) && s.isDefault) { main = &s; break; }
        bool viaDefault = main != nullptr;
        if (!main)
            for (const auto& s : a.streams)
                if (s.kind == StreamKind::Audio && !isSecondaryAudio(s)) { main = &s; break; }
        if (!main) return out;
        out.push_back(make(*main, RoleKind::MainAudio, RoleTier::Inferred, viaDefault ? 0.8 : 0.5, id(),
                           viaDefault ? std::vector<std::string>{"default flag set", "no commentary or description flag or title"}
                                      : std::vector<std::string>{"first audio track", "no audio track carries a default flag"}));
        for (const auto& s : a.streams) {
            if (s.kind != StreamKind::Audio || &s == main || isSecondaryAudio(s) || s.isDefault) continue;
            bool sameLang = !s.language.empty() && s.language == main->language;
            if (sameLang) {
                out.push_back(make(s, RoleKind::Unknown, RoleTier::Inferred, 0.3, id(),
                                   {std::format("second audio track in the same language '{}' as main {}", s.language, desc(*main)),
                                    "default flag not set, no commentary flag or title",
                                    "could be commentary, a dub or an alternate mix; not guessing"}));
            } else if (main->original && !s.language.empty() && !s.original) {
                out.push_back(make(s, RoleKind::Dub, RoleTier::Inferred, 0.6, id(),
                                   {std::format("language '{}' differs from the original-language main {} ('{}')", s.language,
                                                desc(*main), main->language),
                                    "original flag not set on this track"}));
            }
        }
        return out;
    }
};

int groupOf(RoleKind k) {
    switch (k) {
        case RoleKind::ForcedSubtitles: case RoleKind::FullSubtitles: return 1;
        case RoleKind::MainVideo: case RoleKind::AlternateAngle: case RoleKind::Thumbnail:
        case RoleKind::EnhancementLayer: return 2;
        case RoleKind::MainAudio: case RoleKind::Commentary: case RoleKind::Dub:
        case RoleKind::AudioDescription: return 3;
        default: return 0;
    }
}

}  // namespace

std::vector<std::unique_ptr<Rule>> makeRules() {
    std::vector<std::unique_ptr<Rule>> r;
    r.push_back(std::make_unique<DeclaredFlags>());
    r.push_back(std::make_unique<DeclaredHandler>());
    r.push_back(std::make_unique<DeclaredFontAttachment>());
    r.push_back(std::make_unique<DeclaredEnhancementLayer>());
    r.push_back(std::make_unique<TrackNameHints>());
    r.push_back(std::make_unique<TimecodeReference>());
    r.push_back(std::make_unique<AssFontReference>());
    r.push_back(std::make_unique<OrphanDisabled>());
    r.push_back(std::make_unique<SubtitleDensity>());
    r.push_back(std::make_unique<VideoLayout>());
    r.push_back(std::make_unique<AudioLayout>());
    return r;
}

std::vector<Role> mergeRoles(std::vector<Role> in) {
    std::vector<Role> out;
    auto declaredBlocks = [&](const Role& r) {
        return std::ranges::any_of(in, [&](const Role& d) {
            return d.tier == RoleTier::Declared && d.stream == r.stream &&
                   (d.kind == r.kind || (groupOf(r.kind) != 0 && groupOf(d.kind) == groupOf(r.kind)));
        });
    };
    for (auto& r : in) {
        if (r.tier == RoleTier::Inferred && declaredBlocks(r)) continue;
        auto same = std::ranges::find_if(out, [&](const Role& o) {
            return o.stream == r.stream && o.kind == r.kind && o.tier == r.tier;
        });
        if (same == out.end()) {
            out.push_back(std::move(r));
            continue;
        }
        if (r.confidence > same->confidence) {
            same->confidence = r.confidence;
            same->rule = r.rule;
        }
        for (auto& e : r.evidence)
            if (std::ranges::find(same->evidence, e) == same->evidence.end()) same->evidence.push_back(std::move(e));
    }
    std::erase_if(out, [&](const Role& r) {
        return r.kind == RoleKind::Unknown && std::ranges::any_of(out, [&](const Role& o) {
                   return o.stream == r.stream && o.kind != RoleKind::Unknown;
               });
    });
    std::ranges::stable_sort(out, {}, &Role::stream);
    return out;
}

}  // namespace strata::infer

namespace strata {

void inferRoles(const ByteSource& src, Analysis& a) {
    // Roles a parser already set go first and take part in the merge, so a
    // declared one there still suppresses a contradicting inference.
    std::vector<Role> candidates = std::move(a.roles);
    for (const auto& rule : infer::makeRules()) {
        auto got = rule->apply(src, a);
        std::ranges::move(got, std::back_inserter(candidates));
    }
    a.roles = infer::mergeRoles(std::move(candidates));
}

}  // namespace strata
