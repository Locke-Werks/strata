// RIFF family: WAVE (incl. RF64 / BW64 and Broadcast Wave), AVI (incl.
// OpenDML AVIX extents) and any other RIFF form as a generic chunk tree.
#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "../parsers.hpp"
#include "riff_common.hpp"

namespace strata {
namespace {

using namespace riff;

constexpr int kMaxDepth = 16;
constexpr size_t kMaxChunksPerLevel = 200000;
// Lazily expanded runs (movi, idx1) materialise this many nodes per step so a
// multi-hour AVI does not build millions of nodes on one click.
constexpr size_t kLazyBatch = 2000;

struct AviStream {
    Node* strl = nullptr;
    std::string type;     // vids / auds / txts
    std::string handler;  // fccHandler
    uint32_t scale = 0, rate = 0, start = 0, length = 0, sampleSize = 0;
    uint16_t language = 0;
    std::string name;
    std::string compression;  // BITMAPINFOHEADER biCompression
    int32_t width = 0, height = 0;
    uint16_t bitCount = 0;
    WaveFmt wfx;
    std::optional<ByteRange> strf;
    bool hasStrf = false;
};

struct Ctx {
    const ByteSource& src;
    Analysis& a;
    const Options& opt;
    std::string form;  // "WAVE", "AVI ", ...
    bool rf64 = false;
    std::optional<uint64_t> ds64Riff, ds64Data, ds64Samples;
    std::optional<WaveFmt> fmt;
    Node* fmtNode = nullptr;
    std::optional<ByteRange> data;
    Node* dataNode = nullptr;
    std::optional<uint32_t> factSamples;
    std::vector<AviStream> avi;
    std::optional<uint64_t> moviList;  // offset of the 'movi' fourcc, idx1 base
    std::optional<ByteRange> idx1;
    bool avix = false;
    bool odml = false;
    uint32_t aviTotalFrames = 0, odmlTotalFrames = 0, usPerFrame = 0;
    std::map<std::string, std::string> tags;
    bool bext = false;
};

void walk(const ByteSource& src, Node& parent, uint64_t start, uint64_t end, int depth, Ctx* ctx,
          const std::string& listType);

std::string infoTagName(const std::string& id) {
    static const std::array<std::pair<const char*, const char*>, 14> map{{
        {"INAM", "title"}, {"IART", "artist"}, {"ICMT", "comment"}, {"ICRD", "date"},
        {"IGNR", "genre"}, {"ISFT", "encoder"}, {"ICOP", "copyright"}, {"IPRD", "album"},
        {"ITRK", "track"}, {"IPRT", "track"}, {"IENG", "engineer"}, {"ISBJ", "subject"},
        {"IKEY", "keywords"}, {"ILNG", "language"},
    }};
    for (auto& [k, v] : map)
        if (id == k) return v;
    return id;
}

void decodeBext(const ByteSource& src, Node& n, uint64_t p, uint64_t e, Ctx* ctx) {
    Reader r(src, p, e);
    auto desc = strField(n, r, "description", 256);
    auto orig = strField(n, r, "originator", 32);
    strField(n, r, "originatorReference", 32);
    auto date = strField(n, r, "originationDate", 10);
    auto time = strField(n, r, "originationTime", 8);
    auto tp = r.pos();
    uint64_t lo = r.u32le(), hi = r.u32le();
    if (r.ok()) {
        uint64_t tr = lo | (hi << 32);
        auto& f = n.field("timeReference", tr, std::to_string(tr), ByteRange{tp, 8});
        f.note = "samples since midnight";
        if (ctx && ctx->fmt && ctx->fmt->sampleRate)
            f.display = std::format("{} ({:.3f} s)", tr, double(tr) / ctx->fmt->sampleRate);
    }
    auto version = uintField(n, r, "version", 2);
    auto up = r.pos();
    auto umid = r.bytes(64);
    if (r.ok()) {
        bool any = std::any_of(umid.begin(), umid.end(), [](uint8_t b) { return b != 0; });
        n.field("umid", hexString(umid, 64), any ? hexString(umid, 64) : "(none)", ByteRange{up, 64});
    }
    if (r.ok() && version >= 2) {
        static const std::array<const char*, 5> names{"loudnessValue", "loudnessRange", "maxTruePeakLevel",
                                                      "maxMomentaryLoudness", "maxShortTermLoudness"};
        for (int i = 0; i < 5; ++i) {
            auto lp = r.pos();
            int16_t v = static_cast<int16_t>(r.u16le());
            if (!r.ok()) break;
            double d = v / 100.0;
            n.field(names[i], d, std::format("{:.2f} {}", d, i == 1 ? "LU" : (i == 2 ? "dBTP" : "LUFS")),
                    ByteRange{lp, 2});
        }
    }
    // 602 bytes of fixed header, then free-text coding history.
    uint64_t hist = p + 602;
    if (hist < e) {
        Reader h(src, hist, e);
        auto s = h.str(std::min<uint64_t>(e - hist, 8192));
        if (!s.empty()) n.field("codingHistory", s, s, ByteRange{hist, e - hist});
    }
    if (ctx) {
        ctx->bext = true;
        if (!desc.empty()) ctx->tags["bext.description"] = desc;
        if (!orig.empty()) ctx->tags["bext.originator"] = orig;
        if (!date.empty()) ctx->tags["bext.date"] = date + (time.empty() ? "" : " " + time);
    }
}

void decodeCue(const ByteSource& src, Node& n, uint64_t p, uint64_t e) {
    Reader r(src, p, e);
    auto count = uintField(n, r, "cuePoints", 4);
    for (uint64_t i = 0; i < count && i < 4096 && r.remaining() >= 24; ++i) {
        auto& c = n.addChild("entry", std::format("cue[{}]", i), {r.pos(), 24});
        uintField(c, r, "id", 4);
        uintField(c, r, "position", 4);
        fccField(c, r, "chunkId");
        uintField(c, r, "chunkStart", 4);
        uintField(c, r, "blockStart", 4);
        uintField(c, r, "sampleOffset", 4);
    }
}

void decodeSmpl(const ByteSource& src, Node& n, uint64_t p, uint64_t e) {
    Reader r(src, p, e);
    uintField(n, r, "manufacturer", 4);
    uintField(n, r, "product", 4);
    uintField(n, r, "samplePeriodNs", 4);
    uintField(n, r, "midiUnityNote", 4);
    uintField(n, r, "midiPitchFraction", 4);
    uintField(n, r, "smpteFormat", 4);
    uintField(n, r, "smpteOffset", 4);
    auto loops = uintField(n, r, "sampleLoops", 4);
    uintField(n, r, "samplerData", 4);
    for (uint64_t i = 0; i < loops && i < 4096 && r.remaining() >= 24; ++i) {
        auto& c = n.addChild("entry", std::format("loop[{}]", i), {r.pos(), 24});
        uintField(c, r, "cuePointId", 4);
        auto t = uintField(c, r, "type", 4);
        if (!c.fields.empty())
            c.fields.back().display =
                t == 0 ? "0 (forward)" : t == 1 ? "1 (alternating)" : t == 2 ? "2 (backward)" : std::to_string(t);
        uintField(c, r, "start", 4);
        uintField(c, r, "end", 4);
        uintField(c, r, "fraction", 4);
        uintField(c, r, "playCount", 4);
    }
}

void decodeAvih(const ByteSource& src, Node& n, uint64_t p, uint64_t e, Ctx* ctx) {
    Reader r(src, p, e);
    auto us = uintField(n, r, "microSecPerFrame", 4);
    uintField(n, r, "maxBytesPerSec", 4);
    uintField(n, r, "paddingGranularity", 4);
    auto flags = uintField(n, r, "flags", 4);
    if (!n.fields.empty() && r.ok()) {
        std::string d = std::format("0x{:08x}", flags);
        if (flags & 0x10) d += " HASINDEX";
        if (flags & 0x20) d += " MUSTUSEINDEX";
        if (flags & 0x100) d += " ISINTERLEAVED";
        n.fields.back().display = d;
    }
    auto total = uintField(n, r, "totalFrames", 4);
    uintField(n, r, "initialFrames", 4);
    uintField(n, r, "streams", 4);
    uintField(n, r, "suggestedBufferSize", 4);
    uintField(n, r, "width", 4);
    uintField(n, r, "height", 4);
    if (ctx) {
        ctx->usPerFrame = static_cast<uint32_t>(us);
        ctx->aviTotalFrames = static_cast<uint32_t>(total);
    }
}

void decodeStrh(const ByteSource& src, Node& n, uint64_t p, uint64_t e, AviStream* s) {
    Reader r(src, p, e);
    auto type = fccField(n, r, "fccType");
    auto handler = fccField(n, r, "fccHandler");
    uintField(n, r, "flags", 4);
    uintField(n, r, "priority", 2);
    auto lang = uintField(n, r, "language", 2);
    uintField(n, r, "initialFrames", 4);
    auto scale = uintField(n, r, "scale", 4);
    auto rate = uintField(n, r, "rate", 4);
    auto start = uintField(n, r, "start", 4);
    auto length = uintField(n, r, "length", 4);
    uintField(n, r, "suggestedBufferSize", 4);
    uintField(n, r, "quality", 4);
    auto ss = uintField(n, r, "sampleSize", 4);
    if (r.remaining() >= 8) {
        auto fp = r.pos();
        int16_t l = static_cast<int16_t>(r.u16le()), t = static_cast<int16_t>(r.u16le());
        int16_t rr = static_cast<int16_t>(r.u16le()), b = static_cast<int16_t>(r.u16le());
        n.field("frame", std::format("{},{},{},{}", l, t, rr, b), std::format("left {} top {} right {} bottom {}", l, t, rr, b),
                ByteRange{fp, 8});
    }
    if (scale && rate) {
        n.field("rateHz", double(rate) / scale, std::format("{:.6g}", double(rate) / scale));
    }
    if (s) {
        s->type = type;
        s->handler = handler;
        s->scale = static_cast<uint32_t>(scale);
        s->rate = static_cast<uint32_t>(rate);
        s->start = static_cast<uint32_t>(start);
        s->length = static_cast<uint32_t>(length);
        s->sampleSize = static_cast<uint32_t>(ss);
        s->language = static_cast<uint16_t>(lang);
    }
}

void decodeBitmapInfo(const ByteSource& src, Node& n, uint64_t p, uint64_t e, AviStream* s) {
    Reader r(src, p, e);
    uintField(n, r, "size", 4);
    auto wp = r.pos();
    int32_t w = static_cast<int32_t>(r.u32le());
    int32_t h = static_cast<int32_t>(r.u32le());
    if (r.ok()) {
        n.field("width", int64_t{w}, std::to_string(w), ByteRange{wp, 4});
        n.field("height", int64_t{h}, std::format("{}{}", h, h < 0 ? " (top-down)" : ""), ByteRange{wp + 4, 4});
    }
    uintField(n, r, "planes", 2);
    auto bc = uintField(n, r, "bitCount", 2);
    auto cp = r.pos();
    auto raw = r.bytes(4);
    std::string comp;
    if (r.ok()) {
        uint32_t v = raw[0] | (raw[1] << 8) | (raw[2] << 16) | (uint32_t(raw[3]) << 24);
        comp = v == 0 ? "BI_RGB" : v == 3 ? "BI_BITFIELDS" : printableFourcc(raw);
        n.field("compression", comp, comp, ByteRange{cp, 4});
    }
    uintField(n, r, "sizeImage", 4);
    uintField(n, r, "xPelsPerMeter", 4);
    uintField(n, r, "yPelsPerMeter", 4);
    uintField(n, r, "clrUsed", 4);
    uintField(n, r, "clrImportant", 4);
    if (s) {
        s->width = w;
        s->height = h;
        s->bitCount = static_cast<uint16_t>(bc);
        s->compression = comp;
    }
}

void decodeIndx(const ByteSource& src, Node& n, uint64_t p, uint64_t e) {
    Reader r(src, p, e);
    auto lpe = uintField(n, r, "longsPerEntry", 2);
    auto sub = uintField(n, r, "indexSubType", 1);
    auto type = uintField(n, r, "indexType", 1);
    if (r.ok() && !n.fields.empty())
        n.fields.back().display = type == 0 ? "0 (super index)" : type == 1 ? "1 (standard index)" : std::to_string(type);
    (void)sub;
    auto count = uintField(n, r, "entriesInUse", 4);
    fccField(n, r, "chunkId");
    if (type == 0) {
        r.skip(12);
        for (uint64_t i = 0; i < count && i < 4096 && r.remaining() >= 16; ++i) {
            auto& c = n.addChild("entry", std::format("index[{}]", i), {r.pos(), 16});
            uintField(c, r, "offset", 8);
            uintField(c, r, "size", 4);
            uintField(c, r, "duration", 4);
        }
    } else if (type == 1) {
        auto bp = r.pos();
        auto base = r.u64le();
        if (r.ok()) n.field("baseOffset", base, std::to_string(base), ByteRange{bp, 8});
        r.skip(4);
        n.field("entries", count, std::format("{} ({} bytes each)", count, lpe * 4));
    }
}

void decodeIdx1Batch(const ByteSource& src, Node& n, uint64_t start, uint64_t end, uint64_t first) {
    Reader r(src, start, end);
    uint64_t i = first;
    size_t made = 0;
    while (r.remaining() >= 16) {
        if (made == kLazyBatch) {
            uint64_t at = r.pos();
            auto& more = n.addChild("group", "more", {at, end - at});
            more.label = std::format("entries {}..", i);
            more.expanded = false;
            const ByteSource* s = &src;
            more.expand = [s, at, end, i](Node& m) { decodeIdx1Batch(*s, m, at, end, i); };
            return;
        }
        auto& c = n.addChild("entry", std::format("idx1[{}]", i), {r.pos(), 16});
        fccField(c, r, "ckid");
        auto f = uintField(c, r, "flags", 4);
        if (!c.fields.empty() && (f & 0x10)) c.fields.back().display += " KEYFRAME";
        uintField(c, r, "offset", 4);
        uintField(c, r, "size", 4);
        ++i;
        ++made;
    }
}

void decodeLeaf(const ByteSource& src, Node& n, const std::string& id, uint64_t p, uint64_t e, Ctx* ctx,
                const std::string& listType) {
    if (id == "fmt " && listType != "strl") {
        auto f = decodeWaveFormat(src, n, p, e);
        if (ctx && !ctx->fmt) {
            ctx->fmt = f;
            ctx->fmtNode = &n;
        }
        n.label = "Format";
    } else if (id == "fact") {
        Reader r(src, p, e);
        auto v = uintField(n, r, "sampleLength", 4);
        if (ctx && r.ok()) ctx->factSamples = static_cast<uint32_t>(v);
        n.label = "Fact";
    } else if (id == "ds64") {
        Reader r(src, p, e);
        auto rs = uintField(n, r, "riffSize", 8);
        bool okR = r.ok();
        auto ds = uintField(n, r, "dataSize", 8);
        bool okD = r.ok();
        auto sc = uintField(n, r, "sampleCount", 8);
        bool okS = r.ok();
        auto tl = uintField(n, r, "tableLength", 4);
        for (uint64_t i = 0; i < tl && i < 256 && r.remaining() >= 12; ++i) {
            auto& c = n.addChild("entry", std::format("table[{}]", i), {r.pos(), 12});
            fccField(c, r, "chunkId");
            uintField(c, r, "chunkSize", 8);
        }
        if (ctx) {
            if (okR) ctx->ds64Riff = rs;
            if (okD) ctx->ds64Data = ds;
            if (okS) ctx->ds64Samples = sc;
        }
        n.label = "RF64 sizes";
    } else if (id == "data") {
        n.label = "Audio data";
        if (ctx && !ctx->data) {
            ctx->data = ByteRange{p, e - p};
            ctx->dataNode = &n;
        }
    } else if (id == "bext") {
        n.label = "Broadcast Wave extension";
        decodeBext(src, n, p, e, ctx);
    } else if (id == "iXML" || id == "_PMX" || id == "axml") {
        Reader r(src, p, e);
        auto s = r.str(std::min<uint64_t>(e - p, 65536));
        n.field("text", s, s.size() > 4096 ? s.substr(0, 4096) + "..." : s, ByteRange{p, e - p});
        n.label = id == "iXML" ? "iXML metadata" : id == "_PMX" ? "XMP metadata" : "aXML metadata";
    } else if (id == "cue ") {
        n.label = "Cue points";
        decodeCue(src, n, p, e);
    } else if (id == "smpl") {
        n.label = "Sampler";
        decodeSmpl(src, n, p, e);
    } else if (id == "JUNK" || id == "junk" || id == "PAD " || id == "FLLR") {
        n.label = "Padding";
    } else if (id == "avih") {
        n.label = "AVI main header";
        decodeAvih(src, n, p, e, ctx);
    } else if (id == "strh") {
        n.label = "Stream header";
        decodeStrh(src, n, p, e, ctx && !ctx->avi.empty() ? &ctx->avi.back() : nullptr);
    } else if (id == "strf") {
        n.label = "Stream format";
        AviStream* s = ctx && !ctx->avi.empty() ? &ctx->avi.back() : nullptr;
        // Without the strh type the layout is ambiguous; a 40-byte body is
        // almost always a BITMAPINFOHEADER.
        std::string type = s ? s->type : (e - p >= 40 ? "vids" : "auds");
        if (type == "vids") {
            decodeBitmapInfo(src, n, p, e, s);
        } else if (type == "auds") {
            auto f = decodeWaveFormat(src, n, p, e);
            if (s) s->wfx = f;
        }
        if (s) {
            s->strf = ByteRange{p, e - p};
            s->hasStrf = true;
        }
    } else if (id == "strn") {
        Reader r(src, p, e);
        auto s = r.str(std::min<uint64_t>(e - p, 4096));
        n.field("name", s, s, ByteRange{p, e - p});
        n.label = "Stream name";
        if (ctx && !ctx->avi.empty()) ctx->avi.back().name = s;
    } else if (id == "strd") {
        n.label = "Stream codec data";
    } else if (id == "indx") {
        n.label = "OpenDML index";
        decodeIndx(src, n, p, e);
        if (ctx) ctx->odml = true;
    } else if (id == "dmlh") {
        Reader r(src, p, e);
        auto v = uintField(n, r, "totalFrames", 4);
        n.label = "OpenDML header";
        if (ctx) {
            ctx->odml = true;
            if (r.ok()) ctx->odmlTotalFrames = static_cast<uint32_t>(v);
        }
    } else if (id == "idx1") {
        n.label = "Legacy index";
        n.field("entries", (e - p) / 16, std::to_string((e - p) / 16));
        if (ctx) ctx->idx1 = ByteRange{p, e - p};
        n.expanded = false;
        const ByteSource* s = &src;
        n.expand = [s, p, e](Node& m) { decodeIdx1Batch(*s, m, p, e, 0); };
    } else if (listType == "INFO" && id.size() == 4 && id[0] == 'I') {
        Reader r(src, p, e);
        auto s = r.str(std::min<uint64_t>(e - p, 65536));
        n.field("value", s, s, ByteRange{p, e - p});
        auto key = infoTagName(id);
        n.label = key;
        if (ctx && !s.empty()) ctx->tags[key] = s;
    } else if (id.size() == 4 && (id.ends_with("dc") || id.ends_with("db") || id.ends_with("wb") ||
                                  id.ends_with("tx") || id.ends_with("pc"))) {
        n.kind = "frame";
    } else if (id.starts_with("ix")) {
        n.label = "OpenDML standard index";
        decodeIndx(src, n, p, e);
    }
}

// True when `pos` plausibly starts a chunk: a printable fourcc.
bool looksLikeChunk(const ByteSource& src, uint64_t pos) {
    auto v = src.view(pos, 4);
    if (v.size() < 4) return false;
    return std::all_of(v.begin(), v.end(), [](uint8_t c) { return c >= 0x20 && c < 0x7f; });
}

// Parses one chunk header at `pos`, adds its node, decodes or recurses.
// Returns the offset of the next sibling, or 0 to stop.
uint64_t oneChunk(const ByteSource& src, Node& parent, uint64_t pos, uint64_t end, int depth, Ctx* ctx,
                  const std::string& listType) {
    Reader r(src, pos, end);
    std::string id = r.fourcc();
    uint64_t size = r.u32le();
    if (!r.ok()) return 0;
    bool isList = id == "LIST" || id == "RIFF" || id == "RF64" || id == "BW64";
    if (size == 0xFFFFFFFFull && ctx) {
        if (id == "data" && ctx->ds64Data) size = *ctx->ds64Data;
        else if ((id == "RF64" || id == "BW64") && ctx->ds64Riff) size = *ctx->ds64Riff;
    }
    uint64_t room = end - pos - 8;
    bool trunc = size > room;
    uint64_t body = trunc ? room : size;
    uint64_t hdr = isList && body >= 4 ? 12 : 8;
    auto& n = parent.addChild("chunk", id, {pos, 8 + body}, hdr);
    n.truncated = trunc;
    n.field("id", id, id, ByteRange{pos, 4});
    n.field("size", size, std::format("{}", size), ByteRange{pos + 4, 4});
    if (trunc && ctx && depth > 0) {
        bool data = id == "data";
        ctx->a.addDiagnostic(
            {data ? "data-past-eof" : "chunk-truncated", data ? Severity::Error : Severity::Warning,
             data ? "Audio data chunk runs past the end of the file"
                  : std::format("'{}' chunk runs past its container", id),
             data ? "The data chunk declares more bytes than the file holds, so the recording was cut short "
                    "(an interrupted write or a partial copy). Players either stop early or read garbage, and "
                    "tools that trust the header report a duration the file cannot deliver."
                  : "The chunk declares more bytes than its parent or the file holds. Everything after this "
                    "point is unreliable, and readers that trust the size will skip past real data.",
             {std::format("declared {} bytes at offset {}, only {} available", size, pos + 8, room)},
             std::nullopt},
            &n);
    }
    uint64_t p = pos + 8, e = pos + 8 + body;
    if (isList && body >= 4) {
        Reader lr(src, p, e);
        std::string lt = lr.fourcc();
        n.field("type", lt, lt, ByteRange{p, 4});
        n.label = std::format("{} {}", id, lt);
        if (lt == "strl" && ctx) ctx->avi.push_back({.strl = &n});
        if (lt == "movi") {
            if (ctx && !ctx->moviList) ctx->moviList = p;
            n.label = "Movie data";
            n.expanded = false;
            const ByteSource* s = &src;
            n.expand = [s, p, e, depth](Node& m) { walk(*s, m, p + 4, e, depth + 1, nullptr, "movi"); };
        } else if (depth < kMaxDepth) {
            walk(src, n, p + 4, e, depth + 1, ctx, lt);
        }
    } else {
        decodeLeaf(src, n, id, p, e, ctx, listType);
    }
    if (trunc) return 0;
    uint64_t next = e;
    if (size & 1) {
        if (next >= end) {
            if (ctx && next == end && depth > 0 && end == ctx->a.fileSize) {
                ctx->a.addDiagnostic({"chunk-missing-pad", Severity::Info,
                                      std::format("Odd-sized '{}' chunk has no pad byte", id),
                                      "RIFF requires a pad byte after every odd-sized chunk. Here the file ends "
                                      "right after the chunk, so strict readers may treat it as truncated.",
                                      {std::format("size {} at offset {}", size, pos)}, std::nullopt},
                                     &n);
            }
            return next >= end ? 0 : next;
        }
        // Writers that forget the pad shift every following chunk by one;
        // follow whichever offset actually holds a chunk header.
        if (!looksLikeChunk(src, next + 1) && looksLikeChunk(src, next)) {
            if (ctx)
                ctx->a.addDiagnostic({"chunk-missing-pad", Severity::Warning,
                                      std::format("Odd-sized '{}' chunk has no pad byte", id),
                                      "RIFF requires a pad byte after every odd-sized chunk. Without it, strict "
                                      "readers look for the next chunk one byte late and misparse the rest of "
                                      "the file.",
                                      {std::format("size {} at offset {}; next chunk found at {}", size, pos, next)},
                                      std::nullopt},
                                     &n);
        } else {
            ++next;
        }
    }
    return next;
}

void walk(const ByteSource& src, Node& parent, uint64_t start, uint64_t end, int depth, Ctx* ctx,
          const std::string& listType) {
    uint64_t pos = start;
    size_t count = 0;
    while (pos < end && end - pos >= 8) {
        if (!ctx && count == kLazyBatch) {
            auto& more = parent.addChild("group", "more", {pos, end - pos});
            more.label = std::format("chunks {}..", count);
            more.expanded = false;
            const ByteSource* s = &src;
            more.expand = [s, pos, end, depth, listType](Node& m) { walk(*s, m, pos, end, depth, nullptr, listType); };
            return;
        }
        if (count == kMaxChunksPerLevel) break;
        uint64_t next = oneChunk(src, parent, pos, end, depth, ctx, listType);
        if (next <= pos) return;
        pos = next;
        ++count;
    }
    if (pos < end && end - pos > 0 && end - pos < 8) {
        // A few stray bytes inside a list: tolerated, but shown.
        auto& g = parent.addChild("group", "trailing", {pos, end - pos});
        g.label = "Unparsed bytes";
    }
}

std::string wavCodecLabel(const WaveFmt& f) { return codecFromTag(f.effectiveTag(), f.bitsPerSample); }

void buildWave(Ctx& c) {
    Analysis& a = c.a;
    if (!c.fmt) {
        a.addDiagnostic({"fmt-missing", Severity::Error, "WAVE file has no fmt chunk",
                         "Without the fmt chunk nothing says how the samples are encoded (sample rate, channels, "
                         "bit depth), so no player can decode the audio.",
                         {}, std::nullopt},
                        a.root.get());
    }
    if (!c.data) {
        a.addDiagnostic({"data-missing", Severity::Error, "WAVE file has no data chunk",
                         "There is no audio payload to play; the file is either truncated before the samples or "
                         "was never finished.",
                         {}, std::nullopt},
                        a.root.get());
    }
    if (c.fmt && c.data && c.fmtNode && c.dataNode && c.dataNode->range.offset < c.fmtNode->range.offset) {
        a.addDiagnostic({"fmt-after-data", Severity::Warning, "fmt chunk comes after the data chunk",
                         "Streaming readers need the format before the samples; with fmt after data they must seek "
                         "to the end first, which breaks playback from pipes and progressive download.",
                         {}, std::nullopt},
                        c.fmtNode);
    }
    if (!c.fmt) return;
    const WaveFmt& f = *c.fmt;
    Stream s;
    s.id = 0;
    s.kind = StreamKind::Audio;
    s.codec = wavCodecLabel(f);
    s.codecTag = std::format("0x{:04x}", f.formatTag);
    s.sampleRate = f.sampleRate;
    s.channels = f.channels;
    if (f.bitsPerSample) s.bitsPerSample = f.validBits ? f.validBits : f.bitsPerSample;
    s.channelLayout = f.channelMask ? channelLayoutName(f.channelMask) : defaultLayout(f.channels);
    s.timescale = f.sampleRate;
    s.node = c.fmtNode;
    s.codecConfig = f.range;
    if (c.data) {
        uint64_t bytes = c.data->size;
        if (f.blockAlign) s.sampleCount = bytes / f.blockAlign;
        if (f.avgBytesPerSec) s.durationSec = double(bytes) / f.avgBytesPerSec;
        if (c.factSamples && f.sampleRate && f.effectiveTag() != 1 && f.effectiveTag() != 3) {
            s.sampleCount = *c.factSamples;
            s.durationSec = double(*c.factSamples) / f.sampleRate;
        }
        s.startSec = 0.0;
    }
    s.tags = c.tags;
    a.containerDurationSec = s.durationSec;
    a.streams.push_back(std::move(s));
}

std::string aviVideoCodec(std::string fcc) {
    std::string u = fcc;
    for (auto& ch : u) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (u == "MJPG" || u == "AVRN" || u == "LJPG" || u == "JPGL") return "mjpeg";
    if (u == "H264" || u == "X264" || u == "AVC1" || u == "DAVC") return "h264";
    if (u == "HEVC" || u == "H265" || u == "HVC1" || u == "X265") return "hevc";
    if (u == "XVID" || u == "DIVX" || u == "DX50" || u == "FMP4" || u == "MP4V") return "mpeg4";
    if (u == "DIV3" || u == "MP43") return "msmpeg4v3";
    if (u == "MPG2" || u == "MPEG") return "mpeg2video";
    if (u == "DVSD" || u == "DV25" || u == "DV50") return "dvvideo";
    if (u == "FFV1") return "ffv1";
    if (u == "HFYU") return "huffyuv";
    if (u == "VP80") return "vp8";
    if (u == "VP90") return "vp9";
    if (u == "AV01") return "av1";
    if (u == "BI_RGB" || u == "BI_BITFIELDS") return "rawvideo";
    std::string l = fcc;
    for (auto& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return l;
}

void buildAvi(Ctx& c) {
    Analysis& a = c.a;
    for (size_t i = 0; i < c.avi.size(); ++i) {
        const auto& as = c.avi[i];
        Stream s;
        s.id = i;
        s.node = as.strl;
        s.codecConfig = as.strf;
        s.name = as.name;
        if (as.type == "vids") {
            s.kind = StreamKind::Video;
            std::string tag = as.compression.empty() ? as.handler : as.compression;
            s.codecTag = tag;
            s.codec = aviVideoCodec(tag);
            if (as.width) s.width = static_cast<uint32_t>(as.width);
            if (as.height) s.height = static_cast<uint32_t>(as.height < 0 ? -as.height : as.height);
            if (as.scale && as.rate) s.frameRate = double(as.rate) / as.scale;
        } else if (as.type == "auds") {
            s.kind = StreamKind::Audio;
            s.codecTag = std::format("0x{:04x}", as.wfx.formatTag);
            s.codec = codecFromTag(as.wfx.effectiveTag(), as.wfx.bitsPerSample);
            if (as.wfx.sampleRate) s.sampleRate = as.wfx.sampleRate;
            if (as.wfx.channels) {
                s.channels = as.wfx.channels;
                s.channelLayout = as.wfx.channelMask ? channelLayoutName(as.wfx.channelMask) : defaultLayout(as.wfx.channels);
            }
            if (as.wfx.bitsPerSample) s.bitsPerSample = as.wfx.bitsPerSample;
        } else if (as.type == "txts") {
            s.kind = StreamKind::Subtitle;
            s.codecTag = as.handler;
        } else {
            s.kind = StreamKind::Data;
            s.codecTag = as.type;
        }
        s.handler = as.type;
        s.timescale = as.rate;
        if (as.scale && as.rate) {
            s.startSec = double(as.start) * as.scale / as.rate;
            if (as.length) s.durationSec = double(as.length) * as.scale / as.rate;
        }
        a.streams.push_back(std::move(s));
    }
    // idx1 offsets are relative to the 'movi' fourcc in nearly every file;
    // a few writers used absolute offsets, detectable because the first
    // entry then points past the list start.
    if (c.opt.frameIndex && c.idx1 && c.moviList) {
        Reader r(c.src, *c.idx1);
        uint64_t n = c.idx1->size / 16;
        bool absolute = false;
        bool decided = false;
        std::vector<uint64_t> counts(a.streams.size(), 0);
        for (uint64_t i = 0; i < n && r.ok(); ++i) {
            auto ck = r.bytes(4);
            uint32_t flags = r.u32le(), off = r.u32le(), sz = r.u32le();
            if (!r.ok() || ck.size() < 4) break;
            if (ck[0] < '0' || ck[0] > '9' || ck[1] < '0' || ck[1] > '9') continue;  // rec lists, etc.
            size_t sn = size_t((ck[0] - '0') * 10 + (ck[1] - '0'));
            if (sn >= a.streams.size()) continue;
            if (!decided) {
                absolute = off >= *c.moviList && off < c.a.fileSize;
                // A relative offset of 4 lands on the first chunk; prefer that.
                Reader chk(c.src, *c.moviList + off, *c.moviList + off + 4);
                auto rel = chk.bytes(4);
                if (rel.size() == 4 && rel[0] == ck[0] && rel[1] == ck[1]) absolute = false;
                decided = true;
            }
            uint64_t hdrAt = absolute ? off : *c.moviList + off;
            auto& st = a.streams[sn];
            int64_t t = static_cast<int64_t>(counts[sn]);
            if (st.kind == StreamKind::Audio && c.avi[sn].sampleSize)
                t = static_cast<int64_t>(counts[sn]);  // byte-rate audio: chunk ordinal, not samples
            st.samples.push_back({hdrAt + 8, sz, t, t, (flags & 0x10) != 0});
            ++counts[sn];
        }
        for (auto& st : a.streams)
            if (!st.samples.empty() && st.kind == StreamKind::Video) st.sampleCount = st.samples.size();
    }
    for (size_t i = 0; i < a.streams.size(); ++i)
        if (!a.streams[i].sampleCount && c.avi[i].length && a.streams[i].kind == StreamKind::Video)
            a.streams[i].sampleCount = c.avi[i].length;
    double best = 0;
    for (auto& s : a.streams)
        if (s.durationSec) best = std::max(best, *s.durationSec);
    if (best > 0) a.containerDurationSec = best;
    else if (c.usPerFrame && (c.odmlTotalFrames || c.aviTotalFrames))
        a.containerDurationSec = double(c.odmlTotalFrames ? c.odmlTotalFrames : c.aviTotalFrames) * c.usPerFrame / 1e6;
    a.tags = c.tags;
}

class RiffParser final : public ContainerParser {
public:
    std::string_view id() const override { return "riff"; }

    int probe(const ByteSource& src) const override {
        auto v = src.view(0, 12);
        if (v.size() < 12) return v.size() >= 4 && isRiffMagic(v) ? 40 : 0;
        if (!isRiffMagic(v)) return 0;
        std::string form(reinterpret_cast<const char*>(v.data() + 8), 4);
        if (form == "WAVE" || form == "AVI ") return 95;
        return 60;
    }

    void parse(const ByteSource& src, Analysis& a, const Options& opt) const override {
        a.format = "riff";
        a.root = std::make_unique<Node>();
        a.root->kind = "file";
        a.root->name = "file";
        a.root->range = {0, src.size()};
        Ctx c{src, a, opt};
        uint64_t size = src.size();
        auto head = src.view(0, 12);
        if (head.size() < 12 || !isRiffMagic(head)) {
            a.addDiagnostic({"riff-header-truncated", Severity::Error, "RIFF header is incomplete",
                             "The file is shorter than the 12-byte RIFF header, so it cannot hold any chunks.",
                             {std::format("file size {}", size)}, std::nullopt},
                            a.root.get());
            a.formatDetail = "RIFF (truncated)";
            return;
        }
        std::string magic(reinterpret_cast<const char*>(head.data()), 4);
        c.form = std::string(reinterpret_cast<const char*>(head.data() + 8), 4);
        c.rf64 = magic != "RIFF";
        if (c.rf64) {
            // RF64 / BW64 put the real sizes in a ds64 chunk that must come first.
            auto ds = src.view(12, 36);
            if (ds.size() >= 28 && std::string(reinterpret_cast<const char*>(ds.data()), 4) == "ds64") {
                Reader r(src, 20, 44);
                c.ds64Riff = r.u64le();
                c.ds64Data = r.u64le();
                if (!r.ok()) c.ds64Riff.reset(), c.ds64Data.reset();
            } else {
                a.addDiagnostic({"ds64-missing", Severity::Error, std::format("{} file has no leading ds64 chunk", magic),
                                 "RF64 and BW64 store their real 64-bit sizes in ds64. Without it the 32-bit sizes "
                                 "are placeholders and the length of the audio cannot be known.",
                                 {}, std::nullopt},
                                a.root.get());
            }
        }

        uint64_t pos = 0;
        int riffCount = 0;
        while (pos < size && size - pos >= 8 && riffCount < 4096) {
            auto v = src.view(pos, 12);
            if (v.size() < 8 || (riffCount > 0 && !isRiffMagic(v))) break;
            uint64_t declared = Reader(src, pos + 4, pos + 8).u32le();
            if (declared == 0xFFFFFFFFull && c.ds64Riff) declared = *c.ds64Riff;
            uint64_t declEnd = pos + 8 + declared;
            uint64_t next = oneChunk(src, *a.root, pos, size, 0, &c, {});
            Node& top = *a.root->children.back();
            if (riffCount > 0 && top.findField("type") && top.findField("type")->display == "AVIX") c.avix = true;
            if (declEnd > size) {
                a.addDiagnostic({"riff-size-mismatch", Severity::Error, "RIFF size is larger than the file",
                                 "The RIFF header promises more bytes than exist, which almost always means the "
                                 "file was truncated: the end of the recording or the index is missing.",
                                 {std::format("declared end {}, file size {}", declEnd, size)}, std::nullopt},
                                &top);
            }
            ++riffCount;
            if (next == 0 || next <= pos) {
                pos = std::min(declEnd, size);
                break;
            }
            pos = next;
        }
        if (pos < size) {
            uint64_t extra = size - pos;
            auto& g = a.root->addChild("group", "trailing", {pos, extra});
            g.label = "Bytes after RIFF";
            a.addDiagnostic({"riff-size-mismatch", Severity::Warning, "Data after the end of the RIFF chunk",
                             "The RIFF header says the file ends earlier than it does. Readers ignore the extra "
                             "bytes, so anything there (often appended metadata such as ID3) is invisible to most "
                             "players, and a wrong size can also mean a writer forgot to update the header.",
                             {std::format("{} bytes after offset {}", extra, pos)}, std::nullopt},
                            &g);
        }

        if (c.form == "WAVE") {
            a.formatDetail = magic == "RIFF" ? "WAVE" : magic + " WAVE";
            if (c.bext) a.formatDetail += " (Broadcast Wave)";
            buildWave(c);
            a.tags = c.tags;
        } else if (c.form == "AVI ") {
            a.formatDetail = c.avix || c.odml ? "AVI (OpenDML)" : "AVI";
            buildAvi(c);
        } else {
            a.formatDetail = std::format("RIFF {}", c.form);
            a.tags = c.tags;
        }
    }
};

}  // namespace

std::unique_ptr<ContainerParser> makeRiffParser() { return std::make_unique<RiffParser>(); }

}  // namespace strata
