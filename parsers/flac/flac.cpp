// Native FLAC: "fLaC" magic, metadata blocks, then audio frames. Frames are
// found by sync search validated with the header CRC-8 and frame-number
// continuity, because a 14-bit sync pattern alone occurs by chance inside
// compressed audio.
#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../parsers.hpp"

namespace strata {
namespace {

constexpr size_t kMaxBlocks = 4096;
constexpr size_t kFrameBatch = 500;
constexpr size_t kMaxIndexedFrames = 50'000'000;
constexpr size_t kMaxSeekpointFields = 4096;

struct StreamInfo {
    bool valid = false;
    uint32_t minBlock = 0, maxBlock = 0, minFrame = 0, maxFrame = 0;
    uint32_t sampleRate = 0;
    unsigned channels = 0, bps = 0;
    uint64_t totalSamples = 0;
};

struct FrameHdr {
    uint64_t offset = 0;
    unsigned hdrLen = 0;
    bool variable = false;
    unsigned bsCode = 0, srCode = 0, chCode = 0, ssCode = 0;
    uint32_t blockSize = 0, sampleRate = 0;
    unsigned bits = 0;
    uint64_t number = 0;
    uint8_t crc = 0, crcCalc = 0;
    [[nodiscard]] bool crcOk() const { return crc == crcCalc; }
};

uint8_t crc8(std::span<const uint8_t> d) {
    uint8_t c = 0;
    for (uint8_t b : d) {
        c ^= b;
        for (int i = 0; i < 8; ++i) c = static_cast<uint8_t>((c & 0x80) ? (c << 1) ^ 0x07 : c << 1);
    }
    return c;
}

// Structural parse of a frame header; nullopt when any field is reserved or
// invalid. CRC is computed but not enforced here.
std::optional<FrameHdr> parseFrameHeader(std::span<const uint8_t> b, const StreamInfo& si, uint64_t off) {
    if (b.size() < 5) return std::nullopt;
    if (b[0] != 0xFF || (b[1] & 0xFE) != 0xF8) return std::nullopt;
    FrameHdr h;
    h.offset = off;
    h.variable = b[1] & 1;
    h.bsCode = b[2] >> 4;
    h.srCode = b[2] & 0xF;
    h.chCode = b[3] >> 4;
    h.ssCode = (b[3] >> 1) & 7;
    if (h.bsCode == 0 || h.srCode == 15 || h.chCode > 10 || h.ssCode == 3 || (b[3] & 1)) return std::nullopt;
    size_t i = 4;
    uint8_t b0 = b[i++];
    uint64_t v;
    unsigned extra;
    if (!(b0 & 0x80)) {
        v = b0;
        extra = 0;
    } else {
        unsigned ones = 0;
        while (ones < 8 && (b0 & (0x80 >> ones))) ++ones;
        if (ones < 2 || ones > 7) return std::nullopt;
        extra = ones - 1;
        v = ones == 7 ? 0 : (b0 & (0x7F >> ones));
    }
    if (!h.variable && extra > 5) return std::nullopt;  // frame numbers are at most 31 bits
    for (unsigned k = 0; k < extra; ++k) {
        if (i >= b.size() || (b[i] & 0xC0) != 0x80) return std::nullopt;
        v = (v << 6) | (b[i++] & 0x3F);
    }
    h.number = v;
    if (h.bsCode == 6) {
        if (i >= b.size()) return std::nullopt;
        h.blockSize = b[i++] + 1u;
    } else if (h.bsCode == 7) {
        if (i + 1 >= b.size()) return std::nullopt;
        h.blockSize = ((b[i] << 8) | b[i + 1]) + 1u;
        i += 2;
    } else if (h.bsCode == 1) {
        h.blockSize = 192;
    } else if (h.bsCode <= 5) {
        h.blockSize = 576u << (h.bsCode - 2);
    } else {
        h.blockSize = 256u << (h.bsCode - 8);
    }
    static constexpr std::array<uint32_t, 12> rates{0, 88200, 176400, 192000, 8000, 16000,
                                                    22050, 24000, 32000, 44100, 48000, 96000};
    if (h.srCode == 0) {
        h.sampleRate = si.sampleRate;
    } else if (h.srCode < 12) {
        h.sampleRate = rates[h.srCode];
    } else {
        unsigned n = h.srCode == 12 ? 1 : 2;
        if (i + n > b.size()) return std::nullopt;
        uint32_t x = n == 1 ? b[i] : (b[i] << 8) | b[i + 1];
        i += n;
        h.sampleRate = h.srCode == 12 ? x * 1000 : h.srCode == 13 ? x : x * 10;
    }
    static constexpr std::array<unsigned, 8> sizes{0, 8, 12, 0, 16, 20, 24, 32};
    h.bits = h.ssCode == 0 ? si.bps : sizes[h.ssCode];
    if (i >= b.size()) return std::nullopt;
    h.crc = b[i];
    h.crcCalc = crc8(b.first(i));
    h.hdrLen = static_cast<unsigned>(i + 1);
    return h;
}

// Sequential frame finder. Copyable so a lazy "more" node can resume exactly
// where the previous batch stopped.
struct Scanner {
    const ByteSource* src = nullptr;
    uint64_t pos = 0, end = 0;
    StreamInfo si;
    bool started = false, variable = false;
    uint64_t expect = 0;
    FrameHdr prev;
    uint64_t crcFailures = 0;
    std::vector<uint64_t> crcFailAt;

    bool consistent(const FrameHdr& h) const {
        if (!started) return h.crcOk();
        if (h.variable != variable) return false;
        if (h.number == expect) return true;
        // After a damaged frame, resynchronise on the next clean header
        // whose stream parameters match, accepting a forward gap.
        uint64_t bound = variable ? (1ull << 28) : (1ull << 16);
        return h.crcOk() && h.number > expect && h.number - expect < bound && h.srCode == prev.srCode &&
               h.chCode == prev.chCode && h.ssCode == prev.ssCode;
    }

    std::optional<FrameHdr> next() {
        constexpr uint64_t kWin = 1 << 16;
        while (pos < end) {
            uint64_t len = std::min<uint64_t>(kWin + 16, end - pos);
            auto v = src->view(pos, len);
            if (v.size() < 2) return std::nullopt;
            uint64_t scanTo = v.size() > kWin ? kWin : v.size() - 1;
            for (uint64_t i = 0; i < scanTo; ++i) {
                if (v[i] != 0xFF || (v[i + 1] & 0xFE) != 0xF8) continue;
                uint64_t at = pos + i;
                auto hb = src->view(at, std::min<uint64_t>(16, end - at));
                auto h = parseFrameHeader(hb, si, at);
                if (!h || !consistent(*h)) continue;
                if (!h->crcOk()) {
                    ++crcFailures;
                    if (crcFailAt.size() < 16) crcFailAt.push_back(at);
                }
                started = true;
                variable = h->variable;
                expect = variable ? h->number + h->blockSize : h->number + 1;
                prev = *h;
                pos = at + h->hdrLen;
                return h;
            }
            if (v.size() <= kWin) return std::nullopt;
            pos += kWin;
        }
        return std::nullopt;
    }
};

const char* channelAssignment(unsigned c) {
    switch (c) {
        case 8: return "left/side";
        case 9: return "right/side";
        case 10: return "mid/side";
        default: return "independent";
    }
}

void addFrameNode(Node& parent, const FrameHdr& h, uint64_t end, size_t ordinal) {
    auto& n = parent.addChild("frame", std::format("frame[{}]", ordinal), {h.offset, end - h.offset}, h.hdrLen);
    n.field("sync", uint64_t{0x3FFE}, "0x3ffe", ByteRange{h.offset, 2});
    n.field("blockingStrategy", h.variable, h.variable ? "variable" : "fixed", ByteRange{h.offset + 1, 1});
    n.field("blockSize", uint64_t{h.blockSize}, std::to_string(h.blockSize), ByteRange{h.offset + 2, 1});
    n.field("sampleRate", uint64_t{h.sampleRate},
            h.srCode == 0 ? std::format("{} (from STREAMINFO)", h.sampleRate) : std::to_string(h.sampleRate),
            ByteRange{h.offset + 2, 1});
    unsigned ch = h.chCode < 8 ? h.chCode + 1 : 2;
    n.field("channelAssignment", uint64_t{h.chCode}, std::format("{} ({} channels, {})", h.chCode, ch, channelAssignment(h.chCode)),
            ByteRange{h.offset + 3, 1});
    n.field("bitsPerSample", uint64_t{h.bits}, h.ssCode == 0 ? std::format("{} (from STREAMINFO)", h.bits) : std::to_string(h.bits),
            ByteRange{h.offset + 3, 1});
    n.field(h.variable ? "sampleNumber" : "frameNumber", h.number, std::to_string(h.number));
    auto& c = n.field("crc8", uint64_t{h.crc}, std::format("0x{:02x} {}", h.crc, h.crcOk() ? "(ok)" : "(mismatch)"),
                      ByteRange{h.offset + h.hdrLen - 1, 1});
    if (!h.crcOk()) {
        c.note = std::format("computed 0x{:02x}; header bytes are damaged", h.crcCalc);
        n.truncated = false;
    }
}

void fillFrames(Node& n, Scanner sc, std::optional<FrameHdr> cur, size_t ordinal) {
    if (!cur) cur = sc.next();
    size_t made = 0;
    while (cur && made < kFrameBatch) {
        auto nxt = sc.next();
        addFrameNode(n, *cur, nxt ? nxt->offset : sc.end, ordinal++);
        cur = nxt;
        ++made;
    }
    if (cur) {
        auto& more = n.addChild("group", "more", {cur->offset, sc.end - cur->offset});
        more.label = std::format("frames {}..", ordinal);
        more.expanded = false;
        more.expand = [sc, cur, ordinal](Node& m) { fillFrames(m, sc, cur, ordinal); };
    }
}

const char* blockTypeName(unsigned t) {
    switch (t) {
        case 0: return "STREAMINFO";
        case 1: return "PADDING";
        case 2: return "APPLICATION";
        case 3: return "SEEKTABLE";
        case 4: return "VORBIS_COMMENT";
        case 5: return "CUESHEET";
        case 6: return "PICTURE";
        default: return "";
    }
}

uint64_t beField(Node& n, Reader& r, const char* name, unsigned bytes) {
    uint64_t p = r.pos();
    uint64_t v = r.uintBE(bytes);
    if (!r.ok()) return 0;
    n.field(name, v, std::to_string(v), ByteRange{p, bytes});
    return v;
}

StreamInfo decodeStreamInfo(const ByteSource& src, Node& n, uint64_t p, uint64_t e) {
    StreamInfo si;
    Reader r(src, p, e);
    si.minBlock = static_cast<uint32_t>(beField(n, r, "minBlockSize", 2));
    si.maxBlock = static_cast<uint32_t>(beField(n, r, "maxBlockSize", 2));
    si.minFrame = static_cast<uint32_t>(beField(n, r, "minFrameSize", 3));
    si.maxFrame = static_cast<uint32_t>(beField(n, r, "maxFrameSize", 3));
    uint64_t bp = r.pos();
    uint64_t packed = r.u64be();
    if (!r.ok()) return si;
    si.sampleRate = static_cast<uint32_t>(packed >> 44);
    si.channels = static_cast<unsigned>((packed >> 41) & 7) + 1;
    si.bps = static_cast<unsigned>((packed >> 36) & 31) + 1;
    si.totalSamples = packed & ((1ull << 36) - 1);
    n.field("sampleRate", uint64_t{si.sampleRate}, std::to_string(si.sampleRate), ByteRange{bp, 3});
    n.field("channels", uint64_t{si.channels}, std::to_string(si.channels), ByteRange{bp + 2, 1});
    n.field("bitsPerSample", uint64_t{si.bps}, std::to_string(si.bps), ByteRange{bp + 2, 2});
    n.field("totalSamples", si.totalSamples, si.totalSamples ? std::to_string(si.totalSamples) : "0 (unknown)",
            ByteRange{bp + 3, 5});
    uint64_t mp = r.pos();
    auto md5 = r.bytes(16);
    if (r.ok()) {
        bool zero = std::all_of(md5.begin(), md5.end(), [](uint8_t b) { return b == 0; });
        n.field("md5", hexString(md5, 16), zero ? "(not set)" : hexString(md5, 16), ByteRange{mp, 16});
    }
    si.valid = si.sampleRate > 0;
    return si;
}

void decodeVorbisComment(const ByteSource& src, Node& n, uint64_t p, uint64_t e, std::map<std::string, std::string>& tags) {
    Reader r(src, p, e);
    uint64_t vp = r.pos();
    uint32_t vlen = r.u32le();
    if (!r.ok()) return;
    std::string vendor = r.str(std::min<uint64_t>(vlen, r.remaining()));
    n.field("vendor", vendor, vendor, ByteRange{vp, 4 + uint64_t{vlen}});
    if (vlen > r.remaining() + vendor.size()) return;
    uint64_t cp = r.pos();
    uint32_t count = r.u32le();
    if (!r.ok()) return;
    n.field("comments", uint64_t{count}, std::to_string(count), ByteRange{cp, 4});
    for (uint32_t i = 0; i < count && i < 65536; ++i) {
        uint64_t at = r.pos();
        uint32_t len = r.u32le();
        if (!r.ok() || len > r.remaining()) break;
        std::string s = r.str(len);
        auto eq = s.find('=');
        std::string key = eq == std::string::npos ? s : s.substr(0, eq);
        std::string val = eq == std::string::npos ? std::string{} : s.substr(eq + 1);
        n.field(key, val, val, ByteRange{at, 4 + uint64_t{len}});
        std::string lk = key;
        for (auto& ch : lk) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (lk.empty()) continue;
        auto [it, fresh] = tags.try_emplace(lk, val);
        if (!fresh) it->second += "; " + val;
    }
}

void decodeCuesheet(const ByteSource& src, Node& n, uint64_t p, uint64_t e) {
    Reader r(src, p, e);
    uint64_t cp = r.pos();
    auto cat = r.str(128);
    if (!r.ok()) return;
    n.field("mediaCatalogNumber", cat, cat.empty() ? "(none)" : cat, ByteRange{cp, 128});
    beField(n, r, "leadInSamples", 8);
    uint64_t fp = r.pos();
    uint8_t flags = r.u8();
    if (r.ok()) n.field("isCD", (flags & 0x80) != 0, (flags & 0x80) ? "yes" : "no", ByteRange{fp, 1});
    r.skip(258);
    auto tracks = beField(n, r, "tracks", 1);
    for (uint64_t t = 0; t < tracks && r.ok() && r.remaining() >= 36; ++t) {
        uint64_t tp = r.pos();
        auto& tn = n.addChild("entry", std::format("track[{}]", t), {tp, 36});
        beField(tn, r, "offset", 8);
        beField(tn, r, "number", 1);
        uint64_t ip = r.pos();
        auto isrc = r.str(12);
        if (r.ok()) tn.field("isrc", isrc, isrc.empty() ? "(none)" : isrc, ByteRange{ip, 12});
        uint64_t tf = r.pos();
        uint8_t f = r.u8();
        if (r.ok()) {
            tn.field("audio", (f & 0x80) == 0, (f & 0x80) ? "no (data)" : "yes", ByteRange{tf, 1});
            tn.field("preEmphasis", (f & 0x40) != 0, (f & 0x40) ? "yes" : "no", ByteRange{tf, 1});
        }
        r.skip(13);
        auto idx = beField(tn, r, "indexPoints", 1);
        for (uint64_t k = 0; k < idx && r.ok() && r.remaining() >= 12; ++k) {
            auto& in = tn.addChild("entry", std::format("index[{}]", k), {r.pos(), 12});
            beField(in, r, "offset", 8);
            beField(in, r, "number", 1);
            r.skip(3);
        }
        tn.range.size = r.pos() - tp;
    }
}

const char* pictureType(uint64_t t) {
    static constexpr std::array<const char*, 21> names{
        "Other", "32x32 file icon", "Other file icon", "Cover (front)", "Cover (back)", "Leaflet page",
        "Media", "Lead artist", "Artist", "Conductor", "Band", "Composer", "Lyricist", "Recording location",
        "During recording", "During performance", "Screen capture", "Bright coloured fish", "Illustration",
        "Band logotype", "Publisher logotype"};
    return t < names.size() ? names[t] : "Unknown";
}

void decodePicture(const ByteSource& src, Node& n, uint64_t p, uint64_t e) {
    Reader r(src, p, e);
    uint64_t tp = r.pos();
    auto type = r.u32be();
    if (!r.ok()) return;
    n.field("pictureType", uint64_t{type}, std::format("{} ({})", type, pictureType(type)), ByteRange{tp, 4});
    uint64_t mp = r.pos();
    uint32_t ml = r.u32be();
    if (!r.ok() || ml > r.remaining()) return;
    auto mime = r.str(ml);
    n.field("mimeType", mime, mime, ByteRange{mp, 4 + uint64_t{ml}});
    uint64_t dp = r.pos();
    uint32_t dl = r.u32be();
    if (!r.ok() || dl > r.remaining()) return;
    auto desc = r.str(dl);
    n.field("description", desc, desc, ByteRange{dp, 4 + uint64_t{dl}});
    beField(n, r, "width", 4);
    beField(n, r, "height", 4);
    beField(n, r, "colorDepth", 4);
    beField(n, r, "indexedColors", 4);
    uint64_t lp = r.pos();
    uint32_t len = r.u32be();
    if (!r.ok()) return;
    uint64_t avail = r.remaining();
    n.field("dataLength", uint64_t{len}, std::to_string(len), ByteRange{lp, 4});
    n.field("data", uint64_t{len}, std::format("{} bytes", std::min<uint64_t>(len, avail)),
            ByteRange{lp + 4, std::min<uint64_t>(len, avail)});
}

std::string flacLayout(unsigned ch) {
    switch (ch) {
        case 1: return "mono";
        case 2: return "stereo";
        case 3: return "3.0";
        case 4: return "quad";
        case 5: return "5.0";
        case 6: return "5.1";
        case 7: return "6.1";
        case 8: return "7.1";
        default: return {};
    }
}

uint64_t id3Skip(const ByteSource& src) {
    auto v = src.view(0, 10);
    if (v.size() < 10 || v[0] != 'I' || v[1] != 'D' || v[2] != '3') return 0;
    if ((v[6] | v[7] | v[8] | v[9]) & 0x80) return 0;
    uint64_t sz = (uint64_t(v[6]) << 21) | (v[7] << 14) | (v[8] << 7) | v[9];
    return 10 + sz + ((v[5] & 0x10) ? 10 : 0);
}

bool magicAt(const ByteSource& src, uint64_t at) {
    auto v = src.view(at, 4);
    return v.size() == 4 && v[0] == 'f' && v[1] == 'L' && v[2] == 'a' && v[3] == 'C';
}

class FlacParser final : public ContainerParser {
public:
    std::string_view id() const override { return "flac"; }

    int probe(const ByteSource& src) const override {
        if (magicAt(src, 0)) return 100;
        uint64_t skip = id3Skip(src);
        if (skip && magicAt(src, skip)) return 90;
        return 0;
    }

    void parse(const ByteSource& src, Analysis& a, const Options& opt) const override {
        a.format = "flac";
        a.formatDetail = "FLAC";
        uint64_t size = src.size();
        a.root = std::make_unique<Node>();
        Node& root = *a.root;
        root.kind = "file";
        root.name = "file";
        root.range = {0, size};

        uint64_t start = 0;
        if (!magicAt(src, 0)) {
            uint64_t skip = id3Skip(src);
            if (skip && magicAt(src, skip)) {
                auto& id3 = root.addChild("tag", "ID3v2", {0, skip}, 10);
                id3.label = "ID3v2 tag (non-standard in FLAC)";
                a.formatDetail = "FLAC (ID3v2 prefixed)";
                start = skip;
            } else {
                a.addDiagnostic({"flac-magic-missing", Severity::Error, "fLaC signature not found",
                                 "The file does not begin with the FLAC stream marker, so decoders will not "
                                 "recognise it.",
                                 {}, std::nullopt},
                                &root);
                return;
            }
        }
        auto& magic = root.addChild("marker", "fLaC", {start, 4}, 4);
        magic.label = "Stream marker";

        StreamInfo si;
        Node* siNode = nullptr;
        std::optional<ByteRange> siPayload;
        std::map<std::string, std::string> tags;
        std::vector<std::pair<Node*, uint64_t>> seekOffsets;  // (node, max offset)
        uint64_t pos = start + 4;
        bool sawLast = false;
        for (size_t i = 0; i < kMaxBlocks; ++i) {
            if (pos >= size) break;
            if (size - pos < 4) {
                auto& g = root.addChild("group", "trailing", {pos, size - pos});
                g.truncated = true;
                a.addDiagnostic({"flac-block-truncated", Severity::Error, "Metadata block header is cut off",
                                 "The file ends in the middle of the metadata, before any audio frame, so there "
                                 "is nothing to decode.",
                                 {std::format("{} bytes left at offset {}", size - pos, pos)}, std::nullopt},
                                &g);
                pos = size;
                break;
            }
            Reader r(src, pos, size);
            uint8_t h = r.u8();
            uint32_t len = r.u24be();
            bool last = h & 0x80;
            unsigned type = h & 0x7F;
            uint64_t avail = size - pos - 4;
            bool trunc = len > avail;
            uint64_t body = trunc ? avail : len;
            const char* tn = blockTypeName(type);
            auto& n = root.addChild("block", *tn ? tn : std::format("BLOCK_{}", type), {pos, 4 + body}, 4);
            n.truncated = trunc;
            n.field("lastBlock", last, last ? "yes" : "no", ByteRange{pos, 1});
            n.field("blockType", uint64_t{type}, std::format("{}{}{}", type, *tn ? " " : "", tn), ByteRange{pos, 1});
            n.field("length", uint64_t{len}, std::to_string(len), ByteRange{pos + 1, 3});
            if (trunc) {
                a.addDiagnostic({"flac-block-truncated", Severity::Error,
                                 std::format("{} block runs past the end of the file", n.name),
                                 "The metadata block declares more bytes than the file holds, so the file was cut "
                                 "short before any audio. Decoders will reject it or play nothing.",
                                 {std::format("declared {} bytes, {} available", len, avail)}, std::nullopt},
                                &n);
            }
            if (i == 0 && type != 0) {
                a.addDiagnostic({"flac-streaminfo-not-first", Severity::Error, "STREAMINFO is not the first metadata block",
                                 "The FLAC format requires STREAMINFO first: it carries the sample rate, channel "
                                 "count and bit depth. Strict decoders refuse the file, and others may guess the "
                                 "format wrongly.",
                                 {std::format("first block is {} at offset {}", n.name, pos)}, std::nullopt},
                                &n);
            }
            uint64_t p = pos + 4, e = pos + 4 + body;
            switch (type) {
                case 0:
                    n.label = "Stream info";
                    if (!si.valid) {
                        si = decodeStreamInfo(src, n, p, e);
                        siNode = &n;
                        siPayload = ByteRange{p, body};
                    }
                    break;
                case 1: n.label = "Padding"; break;
                case 2: {
                    n.label = "Application";
                    Reader ar(src, p, e);
                    uint64_t ip = ar.pos();
                    auto idv = ar.fourcc();
                    if (ar.ok()) n.field("applicationId", idv, idv, ByteRange{ip, 4});
                    if (body >= 4) n.field("dataLength", body - 4, std::to_string(body - 4));
                    break;
                }
                case 3: {
                    n.label = "Seek table";
                    Reader sr(src, p, e);
                    uint64_t points = body / 18, maxOff = 0;
                    n.field("points", points, std::to_string(points));
                    for (uint64_t k = 0; k < points && sr.ok(); ++k) {
                        uint64_t at = sr.pos();
                        uint64_t sample = sr.u64be(), off = sr.u64be();
                        uint32_t fs = sr.u16be();
                        if (!sr.ok()) break;
                        bool placeholder = sample == ~uint64_t{0};
                        if (!placeholder) maxOff = std::max(maxOff, off);
                        if (k < kMaxSeekpointFields)
                            n.field(std::format("point[{}]", k), sample,
                                    placeholder ? "placeholder"
                                                : std::format("sample {} at +{} ({} samples)", sample, off, fs),
                                    ByteRange{at, 18});
                    }
                    seekOffsets.emplace_back(&n, maxOff);
                    break;
                }
                case 4:
                    n.label = "Vorbis comment";
                    decodeVorbisComment(src, n, p, e, tags);
                    break;
                case 5:
                    n.label = "Cue sheet";
                    decodeCuesheet(src, n, p, e);
                    break;
                case 6:
                    n.label = "Picture";
                    decodePicture(src, n, p, e);
                    break;
                default:
                    if (type == 127)
                        a.addDiagnostic({"flac-invalid-block-type", Severity::Error, "Metadata block type 127 is invalid",
                                         "Type 127 is forbidden because it could be mistaken for a frame sync; the "
                                         "metadata is damaged from here on.",
                                         {}, std::nullopt},
                                        &n);
                    break;
            }
            pos = e;
            if (trunc) break;
            if (last) {
                sawLast = true;
                break;
            }
        }
        (void)sawLast;
        uint64_t audioStart = std::min(pos, size);

        if (!si.valid) {
            a.addDiagnostic({"flac-streaminfo-missing", Severity::Error, "No usable STREAMINFO block",
                             "Without STREAMINFO a decoder does not know the sample rate, channels or bit depth, and "
                             "frames that defer those values to STREAMINFO cannot be decoded.",
                             {}, std::nullopt},
                            &root);
        } else if (si.totalSamples == 0) {
            a.addDiagnostic({"flac-total-samples-unknown", Severity::Info, "Total sample count is not stated",
                             "STREAMINFO leaves the total sample count at 0 (unknown), usually because the encoder "
                             "was streaming. Players cannot show the duration or seek accurately without scanning "
                             "the whole file.",
                             {}, std::nullopt},
                            siNode);
        }
        for (auto& [node, maxOff] : seekOffsets) {
            if (audioStart + maxOff >= size && maxOff > 0) {
                a.addDiagnostic({"flac-seekpoint-past-eof", Severity::Warning, "Seek table points past the end of the file",
                                 "A seek point targets a byte offset the file does not contain. Seeking there fails "
                                 "or lands on garbage, which usually means the file was truncated after encoding.",
                                 {std::format("furthest point at {} (+{}), file size {}", audioStart + maxOff, maxOff, size)},
                                 std::nullopt},
                                node);
            }
        }

        Scanner sc;
        sc.src = &src;
        sc.pos = audioStart;
        sc.end = size;
        sc.si = si;
        if (audioStart < size) {
            auto& frames = root.addChild("group", "frames", {audioStart, size - audioStart});
            frames.label = "Audio frames";
            frames.expanded = false;
            frames.expand = [sc](Node& m) { fillFrames(m, sc, std::nullopt, 0); };
        }

        Stream s;
        s.id = 0;
        s.kind = StreamKind::Audio;
        s.codec = "flac";
        s.codecTag = "fLaC";
        s.node = siNode;
        s.codecConfig = siPayload;
        if (si.valid) {
            s.sampleRate = si.sampleRate;
            s.channels = si.channels;
            s.bitsPerSample = si.bps;
            s.channelLayout = flacLayout(si.channels);
            s.timescale = si.sampleRate;
            s.startSec = 0.0;
            if (si.totalSamples) {
                s.sampleCount = si.totalSamples;
                s.durationSec = double(si.totalSamples) / si.sampleRate;
            }
        }

        if (opt.frameIndex && audioStart < size) {
            Scanner ix = sc;
            auto cur = ix.next();
            uint64_t fixedBlock = cur ? cur->blockSize : 0;
            uint64_t lastEnd = 0;
            while (cur && s.samples.size() < kMaxIndexedFrames) {
                auto nxt = ix.next();
                uint64_t end = nxt ? nxt->offset : size;
                int64_t t = static_cast<int64_t>(cur->variable ? cur->number : cur->number * fixedBlock);
                s.samples.push_back({cur->offset, end - cur->offset, t, t, true});
                lastEnd = static_cast<uint64_t>(t) + cur->blockSize;
                cur = nxt;
            }
            if (!s.samples.empty() && !s.sampleCount && si.valid) {
                s.sampleCount = lastEnd;
                s.durationSec = double(lastEnd) / si.sampleRate;
            }
            if (ix.crcFailures) {
                Diagnostic d{"flac-crc8-mismatch", Severity::Error,
                             std::format("{} frame header{} failed the CRC-8 check", ix.crcFailures,
                                         ix.crcFailures == 1 ? "" : "s"),
                             "The header checksum does not match, so the frame header bytes are corrupt. Decoders "
                             "drop such frames, which plays as a gap or a click, and the damage often extends into "
                             "the audio data.",
                             {},
                             std::nullopt};
                for (auto at : ix.crcFailAt) d.evidence.push_back(std::format("frame at offset {}", at));
                if (!ix.crcFailAt.empty()) d.range = ByteRange{ix.crcFailAt.front(), 1};
                a.addDiagnostic(std::move(d), root.findChild("frames"));
            }
            if (s.samples.empty()) {
                a.addDiagnostic({"flac-no-frames", Severity::Error, "No audio frames found",
                                 "After the metadata there is no valid frame header, so the file contains no "
                                 "decodable audio.",
                                 {}, std::nullopt},
                                root.findChild("frames"));
            }
        }

        s.tags = tags;
        a.tags = tags;
        a.containerDurationSec = s.durationSec;
        a.streams.push_back(std::move(s));
    }
};

}  // namespace

std::unique_ptr<ContainerParser> makeFlacParser() { return std::make_unique<FlacParser>(); }

}  // namespace strata
