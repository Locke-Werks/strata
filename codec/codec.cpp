// The codec bridge: decodes each stream's configuration record into
// Stream::codecParams, labels the HDR format, asks libavcodec for a second
// opinion, and flags container metadata the bitstream contradicts.
// Input conventions for parsers are documented in codec_detail.hpp.
#include <cmath>
#include <format>
#include <string>

#include "codec_detail.hpp"
#include "strata/pipeline.hpp"

namespace strata {

namespace {

using namespace codec;

std::string normalizeCodec(const Stream& st) {
    if (!st.codec.empty()) return st.codec;
    const std::string& t = st.codecTag;
    if (t == "avc1" || t == "avc3" || t == "V_MPEG4/ISO/AVC") return "h264";
    if (t == "hvc1" || t == "hev1" || t == "dvh1" || t == "dvhe" || t == "V_MPEGH/ISO/HEVC") return "hevc";
    if (t == "av01" || t == "V_AV1") return "av1";
    if (t == "vp09" || t == "V_VP9") return "vp9";
    if (t == "mp4a" || t.starts_with("A_AAC")) return "aac";
    if (t == "Opus" || t == "A_OPUS") return "opus";
    if (t == "fLaC" || t == "A_FLAC") return "flac";
    if (t == "ac-3" || t == "A_AC3") return "ac3";
    if (t == "ec-3" || t == "A_EAC3") return "eac3";
    return {};
}

// Finds a descendant node by name without forcing lazy expansion: colour boxes
// sit inside sample entries, which parsers decode eagerly.
const Node* findDescendant(const Node& n, std::string_view name, int depth = 0) {
    if (depth > 8) return nullptr;
    for (const auto& c : n.children) {
        if (c->name == name) return c.get();
        if (const Node* f = findDescendant(*c, name, depth + 1)) return f;
    }
    return nullptr;
}

std::optional<ByteRange> sideRange(const Stream& st, const char* tag, std::initializer_list<std::string_view> boxes,
                                   uint64_t fileSize) {
    if (auto it = st.tags.find(tag); it != st.tags.end())
        if (auto r = parseRangeTag(it->second); r && r->end() <= fileSize && r->size > 0) return r;
    if (st.node)
        for (auto b : boxes)
            if (const Node* n = findDescendant(*st.node, b)) return n->range;
    return std::nullopt;
}

void mismatch(Analysis& a, const Stream& st, std::string what, std::string container, std::string bitstream,
              std::string why) {
    Diagnostic d;
    d.id = "codec-metadata-mismatch";
    d.severity = Severity::Warning;
    d.title = std::format("Stream {} {}: container says {}, bitstream says {}", st.index, what, container, bitstream);
    d.explanation = std::move(why);
    d.evidence.push_back(std::format("container {}: {}", what, container));
    d.evidence.push_back(std::format("bitstream {}: {}", what, bitstream));
    d.range = st.codecConfig;
    d.stream = st.index;
    a.addDiagnostic(std::move(d), st.node);
}

void enrichStream(const ByteSource& src, Analysis& a, Stream& st, const Options& opt) {
    std::string c = normalizeCodec(st);
    std::vector<Field>& out = st.codecParams;
    const size_t preexisting = out.size();
    Summary s;
    std::optional<ByteRange> cfg;
    if (st.codecConfig && st.codecConfig->size > 0 && st.codecConfig->end() <= src.size()) cfg = st.codecConfig;
    ByteRange extradata{};
    bool video = false;

    if (c == "h264" && cfg) {
        video = true;
        parseAvcC(src, *cfg, out, s);
        extradata = boxPayload(src, *cfg, {"avcC"});
    } else if (c == "hevc" && cfg) {
        video = true;
        parseHvcC(src, *cfg, out, s);
        extradata = boxPayload(src, *cfg, {"hvcC"});
    } else if (c == "av1" && cfg) {
        video = true;
        parseAv1C(src, *cfg, out, s);
        extradata = boxPayload(src, *cfg, {"av1C"});
    } else if (c == "vp9" && cfg) {
        video = true;
        auto head = src.view(cfg->offset, 8);
        // Matroska VP9 CodecPrivate is a feature list, not vpcC.
        bool isBox = head.size() == 8 && std::string_view(reinterpret_cast<const char*>(head.data() + 4), 4) == "vpcC";
        if (isBox || st.codecTag == "vp09") parseVpcC(src, *cfg, out, s);
    } else if (c == "aac" && cfg) {
        auto first = src.view(boxPayload(src, *cfg, {"esds"}).offset, 1);
        // An ASC never begins with a zero byte (object type 0 is invalid); an
        // esds full box always does (version 0).
        bool isEsds = !first.empty() && first[0] == 0;
        if (isEsds) parseEsds(src, *cfg, out, s);
        else parseAudioSpecificConfig(src, *cfg, Out(out, "asc."), s);
        if (s.audioSpecificConfig) extradata = *s.audioSpecificConfig;
    } else if (c == "opus" && cfg) {
        parseOpusConfig(src, *cfg, out, s);
        auto head = src.view(cfg->offset, 8);
        if (head.size() == 8 && std::string_view(reinterpret_cast<const char*>(head.data()), 8) == "OpusHead")
            extradata = *cfg;
    } else if (c == "flac" && cfg) {
        parseFlacConfig(src, *cfg, out, s);
    } else if (c == "ac3" && cfg) {
        parseDac3(src, *cfg, out, s);
    } else if (c == "eac3" && cfg) {
        parseDec3(src, *cfg, out, s);
    }
    if (st.kind == StreamKind::Video) video = true;

    if (video) {
        if (auto r = sideRange(st, "dv_config_range", {"dvcC", "dvvC", "dvwC"}, src.size())) parseDoviConfig(src, *r, out, s);
        if (auto r = sideRange(st, "colr_range", {"colr"}, src.size())) {
            // Container colour wins over the VUI only when the VUI is silent;
            // when both speak and disagree, that is reported below.
            Summary cs;
            parseColr(src, *r, out, cs);
            if (cs.transfer && !s.transfer) {
                s.primaries = cs.primaries;
                s.transfer = cs.transfer;
                s.matrix = cs.matrix;
            } else if (cs.transfer && s.transfer && (*cs.transfer != *s.transfer || cs.primaries != s.primaries)) {
                mismatch(a, st, "colour description",
                         std::format("primaries {} transfer {} matrix {}", cs.primaries.value_or(-1), *cs.transfer,
                                     cs.matrix.value_or(-1)),
                         std::format("primaries {} transfer {} matrix {}", s.primaries.value_or(-1), *s.transfer,
                                     s.matrix.value_or(-1)),
                         "The colr box and the codec's own colour description disagree. Players differ in which they "
                         "trust, so the same file can render with different colours, or as SDR in one player and HDR "
                         "in another.");
            }
            if (cs.fullRange && !s.fullRange) s.fullRange = cs.fullRange;
        }
        if (auto r = sideRange(st, "mdcv_range", {"mdcv", "SmDm"}, src.size())) parseMdcv(src, *r, out, s);
        if (auto r = sideRange(st, "clli_range", {"clli", "CoLL"}, src.size())) parseClli(src, *r, out, s);
        if (c == "hevc" && !st.samples.empty() && st.samples[0].size <= (16u << 20))
            scanSampleSei(src, ByteRange{st.samples[0].offset, st.samples[0].size}, true, out, s);
    }

    // Summary fields without a prefix, so a reader need not know the record.
    std::vector<Field> head;
    Out o(head, "");
    if (!s.profile.empty()) o.add("profile", s.profile);
    if (!s.level.empty()) o.add("level", s.level);
    if (!s.tier.empty()) o.add("tier", s.tier);
    if (s.width && s.height) o.add("resolution", std::format("{}x{}", *s.width, *s.height));
    if (s.sarNum && s.sarDen) o.add("sample_aspect_ratio", std::format("{}:{}", *s.sarNum, *s.sarDen));
    if (!s.chromaFormat.empty()) o.add("chroma_format", s.chromaFormat);
    if (s.bitDepth) o.add("bit_depth", int64_t{*s.bitDepth});
    if (s.frameRate) o.add("frame_rate", *s.frameRate, std::format("{:.3f}", *s.frameRate), {}, "as stated by the bitstream");
    if (s.primaries) o.add("colour_primaries", primariesName(static_cast<uint64_t>(*s.primaries)));
    if (s.transfer) o.add("transfer_characteristics", transferName(static_cast<uint64_t>(*s.transfer)));
    if (s.matrix) o.add("matrix_coefficients", matrixName(static_cast<uint64_t>(*s.matrix)));
    if (s.fullRange) o.add("color_range", *s.fullRange ? "full" : "limited");
    if (video && (cfg || s.dvProfile || s.transfer)) o.add("hdr_format", hdrFormat(s));
    if (s.sampleRate) o.add("sample_rate", uint64_t{s.extSampleRate.value_or(*s.sampleRate)},
                            std::format("{} Hz", s.extSampleRate.value_or(*s.sampleRate)), {},
                            s.extSampleRate ? "SBR output rate; the core codes at half" : "");
    if (s.channels) o.add("channels", uint64_t{*s.channels});
    // Summary first, after any fields a parser supplied itself.
    out.insert(out.begin() + static_cast<std::ptrdiff_t>(preexisting), head.begin(), head.end());

    for (const auto& m : s.malformed) {
        Diagnostic d;
        d.id = "codec-config-malformed";
        d.severity = Severity::Warning;
        d.title = std::format("Stream {}: codec configuration is damaged", st.index);
        d.explanation = "A decoder initialises from this record. When it is truncated or out of range, players may "
                        "refuse the stream or guess its format, and the values shown here are incomplete.";
        d.evidence.push_back(m);
        d.range = st.codecConfig;
        d.stream = st.index;
        a.addDiagnostic(std::move(d), st.node);
    }

    LibavResult lav;
    if (opt.decodeCodec && !c.empty() && (cfg || !st.samples.empty())) {
        lav = crossCheckLibav(src, st, s, extradata);
        if (lav.ran) {
            Out l(out, "libav.");
            if (lav.width && lav.height) l.add("resolution", std::format("{}x{}", *lav.width, *lav.height));
            if (!lav.pixFmt.empty()) l.add("pix_fmt", lav.pixFmt);
            if (!lav.profileName.empty()) l.add("profile", lav.profileName);
            if (lav.sampleRate) l.add("sample_rate", int64_t{*lav.sampleRate});
            if (lav.channels) l.add("channels", int64_t{*lav.channels});
            if (!lav.error.empty()) l.add("note", lav.error);
            if (lav.width && s.width && (*lav.width != static_cast<int>(*s.width) || *lav.height != static_cast<int>(*s.height)))
                mismatch(a, st, "decoded size", std::format("{}x{} (configuration record)", *s.width, *s.height),
                         std::format("{}x{} (libavcodec, first keyframe)", *lav.width, *lav.height),
                         "The configuration record and the frames it describes disagree on picture size. The record "
                         "is stale or was rewritten without re-encoding, and a decoder that allocates from it may "
                         "fail or scale.");
        }
    }

    // Container claims against the bitstream.
    std::optional<uint32_t> bw = s.width, bh = s.height;
    if (!bw && lav.width) {
        bw = static_cast<uint32_t>(*lav.width);
        bh = static_cast<uint32_t>(*lav.height);
    }
    if (st.width && st.height && bw && bh && (*st.width != *bw || *st.height != *bh)) {
        // A container that stores display size for anamorphic video is
        // stating the aspect-corrected width, not contradicting the SPS.
        bool anamorphic = false;
        if (s.sarNum && s.sarDen && *s.sarDen) {
            double disp = static_cast<double>(*bw) * *s.sarNum / *s.sarDen;
            anamorphic = std::abs(disp - *st.width) <= 2.0 && *st.height == *bh;
        }
        if (!anamorphic)
            mismatch(a, st, "picture size", std::format("{}x{}", *st.width, *st.height), std::format("{}x{}", *bw, *bh),
                     "Players size the output window and editors size the timeline from the container value, while "
                     "the decoder produces the bitstream size. A disagreement means stretched or letterboxed "
                     "playback, or a rejected import.");
    }
    if (st.frameRate && s.frameRate && *st.frameRate > 0 &&
        std::abs(*st.frameRate - *s.frameRate) / *st.frameRate > 0.01) {
        mismatch(a, st, "frame rate", std::format("{:.3f} fps", *st.frameRate), std::format("{:.3f} fps", *s.frameRate),
                 "The bitstream timing information states a fixed rate that differs from the container's nominal "
                 "rate. Tools that trust the VUI (transcoders, hardware decoders) will time frames differently from "
                 "tools that trust the container, causing drift or audio sync errors.");
    }
    std::optional<uint32_t> brate = s.extSampleRate ? s.extSampleRate : s.sampleRate;
    if (st.sampleRate && brate && *st.sampleRate != *brate && !(s.sampleRate && *st.sampleRate == *s.sampleRate)) {
        mismatch(a, st, "sample rate", std::format("{} Hz", *st.sampleRate), std::format("{} Hz", *brate),
                 "Audio played at the container's rate instead of the coded rate runs at the wrong speed and pitch, "
                 "and drifts out of sync with the picture.");
    }
    std::optional<uint32_t> bch = s.channels;
    if (!bch && lav.channels && *lav.channels > 0) bch = static_cast<uint32_t>(*lav.channels);
    bool psStereo = s.ps && bch && *bch == 1 && st.channels && *st.channels == 2;
    if (st.channels && bch && *st.channels != *bch && !psStereo && c != "eac3") {
        mismatch(a, st, "channel count", std::format("{}", *st.channels), std::format("{}", *bch),
                 "Mixers and players build the output layout from the container's count. When the stream decodes "
                 "to a different number of channels, channels get dropped, duplicated or routed to the wrong "
                 "speakers.");
    }
}

}  // namespace

void enrichCodecs(const ByteSource& src, Analysis& a, const Options& opt) {
    for (auto& st : a.streams) {
        enrichStream(src, a, st, opt);
    }
}

}  // namespace strata
