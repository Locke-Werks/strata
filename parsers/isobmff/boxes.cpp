// Field decoders for individual ISO BMFF / QuickTime boxes.
#include <algorithm>
#include <format>
#include <unordered_set>

#include "internal.hpp"

namespace strata::isobmff {

namespace {

constexpr uint64_t kMaxEntries = 64;  // table rows listed as fields; the rest are summarized

// Reads fields with their byte ranges into a node.
struct FR {
    Reader r;
    Node& n;
    unsigned ver = 0;
    uint32_t flags = 0;

    FR(const ByteSource& s, Node& node, uint64_t b, uint64_t e) : r(s, b, e), n(node) {}

    bool ok() const { return r.ok(); }
    uint64_t pos() const { return r.pos(); }
    uint64_t left() const { return r.remaining(); }

    uint64_t u(std::string name, unsigned bytes, std::string display = {}) {
        auto p = r.pos();
        auto v = r.uintBE(bytes);
        if (r.ok()) n.field(std::move(name), v, std::move(display), ByteRange{p, bytes});
        return v;
    }
    uint64_t uv(std::string name, unsigned bytes) { return u(std::move(name), ver == 1 ? bytes * 2 : bytes); }
    int64_t s(std::string name, unsigned bytes) {
        auto p = r.pos();
        auto raw = r.uintBE(bytes);
        int64_t v = bytes == 8 ? int64_t(raw) : int64_t(raw << (64 - bytes * 8)) >> (64 - bytes * 8);
        if (r.ok()) n.field(std::move(name), v, {}, ByteRange{p, bytes});
        return v;
    }
    double fixed(std::string name, unsigned bytes, unsigned frac, bool isSigned = false) {
        auto p = r.pos();
        auto raw = r.uintBE(bytes);
        double v = isSigned ? double(int64_t(raw << (64 - bytes * 8)) >> (64 - bytes * 8)) : double(raw);
        v /= double(uint64_t{1} << frac);
        if (r.ok()) n.field(std::move(name), v, std::format("{:g}", v), ByteRange{p, bytes});
        return v;
    }
    std::string cc(std::string name) {
        auto p = r.pos();
        auto v = r.u32be();
        auto t = fourccText(v);
        if (r.ok()) n.field(std::move(name), t, {}, ByteRange{p, 4});
        return t;
    }
    // NUL-terminated string, or up to the end.
    std::string cstr(std::string name) {
        auto p = r.pos();
        std::string s;
        while (r.remaining()) {
            auto ch = r.u8();
            if (!ch) break;
            s += char(ch);
            if (s.size() > 4096) break;
        }
        n.field(std::move(name), s, {}, ByteRange{p, r.pos() - p});
        return s;
    }
    std::string rest(std::string name) {
        auto p = r.pos();
        auto len = std::min<uint64_t>(r.remaining(), 4096);
        auto s = r.str(len);
        n.field(std::move(name), s, {}, ByteRange{p, len});
        return s;
    }
    void skip(uint64_t k) { r.skip(k); }
    void full() {
        ver = unsigned(u("version", 1));
        auto p = r.pos();
        flags = r.u24be();
        if (r.ok()) n.field("flags", uint64_t{flags}, std::format("0x{:06x}", flags), ByteRange{p, 3});
    }
    void row(uint64_t i, uint64_t start, std::string text) {
        n.field(std::format("entry[{}]", i), text, {}, ByteRange{start, r.pos() - start});
    }
};

// Checks a table fits its box before rows are read; flags the box otherwise.
bool tableFits(Ctx& c, Node& n, FR& f, uint64_t count, uint64_t rowSize) {
    if (rowSize == 0 || count <= f.left() / rowSize) return true;
    if (!n.truncated)
        addDiag(c, &n, "box-table-overrun", Severity::Error,
                std::format("'{}' declares more entries than its box holds", n.name),
                "The entry count times the entry size exceeds the box payload. Readers that trust the count "
                "read past the box into unrelated data, and sample timing or placement derived from this "
                "table is unreliable.",
                {std::format("{} entries of {} bytes, {} bytes available", count, rowSize, f.left())});
    return false;
}

void moreNote(FR& f, uint64_t count) {
    if (count > kMaxEntries)
        f.n.field("entries_listed", kMaxEntries, std::format("first {} of {} listed", kMaxEntries, count));
}

std::string isoLanguage(uint16_t v) {
    if (v < 0x400) {
        static const char* kMac[] = {"eng", "fra", "deu", "ita", "nld", "swe", "spa", "dan", "por", "nor",
                                     "heb", "jpn", "ara", "fin", "ell", "isl", "mlt", "tur", "hrv", "zho",
                                     "urd", "hin", "tha", "kor", "lit", "pol", "hun", "est", "lav"};
        if (v < std::size(kMac)) return kMac[v];
        return "und";
    }
    if (v == 0x7fff) return "und";
    std::string s;
    for (int sh : {10, 5, 0}) s += char(((v >> sh) & 0x1f) + 0x60);
    return s;
}

void decodeFtyp(FR& f) {
    f.cc("major_brand");
    f.u("minor_version", 4);
    unsigned i = 0;
    std::string all;
    while (f.left() >= 4 && i < 64) {
        auto b = f.cc(std::format("compatible[{}]", i++));
        all += (all.empty() ? "" : ", ") + b;
    }
    f.n.field("compatible_brands", all);
}

void decodeMvhd(FR& f) {
    f.full();
    f.uv("creation_time", 4);
    f.uv("modification_time", 4);
    auto ts = f.u("timescale", 4);
    auto d = f.uv("duration", 4);
    if (ts && f.ok()) f.n.fields.back().note = std::format("{:.3f} s", double(d) / double(ts));
    f.fixed("rate", 4, 16, true);
    f.fixed("volume", 2, 8, true);
    f.skip(10);
    f.skip(36);  // matrix
    f.skip(24);
    f.u("next_track_ID", 4);
}

void decodeTkhd(FR& f) {
    f.full();
    f.n.fields.back().note = std::format("{}{}{}", f.flags & 1 ? "enabled " : "disabled ",
                                         f.flags & 2 ? "in-movie " : "", f.flags & 4 ? "in-preview" : "");
    f.uv("creation_time", 4);
    f.uv("modification_time", 4);
    f.u("track_ID", 4);
    f.skip(4);
    f.uv("duration", 4);
    f.skip(8);
    f.s("layer", 2);
    f.s("alternate_group", 2);
    f.fixed("volume", 2, 8, true);
    f.skip(2);
    f.skip(36);
    f.fixed("width", 4, 16);
    f.fixed("height", 4, 16);
}

void decodeMdhd(FR& f) {
    f.full();
    f.uv("creation_time", 4);
    f.uv("modification_time", 4);
    auto ts = f.u("timescale", 4);
    auto d = f.uv("duration", 4);
    if (ts && f.ok()) f.n.fields.back().note = std::format("{:.3f} s", double(d) / double(ts));
    auto p = f.pos();
    auto lang = uint16_t(f.r.u16be());
    if (f.ok()) f.n.field("language", isoLanguage(lang), {}, ByteRange{p, 2});
    f.u("quality", 2);
}

void decodeHdlr(Ctx& c, FR& f) {
    f.full();
    f.cc("pre_defined");
    auto t = f.cc("handler_type");
    f.skip(12);
    if (f.left()) {
        auto p = f.pos();
        auto len = std::min<uint64_t>(f.left(), 4096);
        auto b = f.r.bytes(len);
        std::string s(reinterpret_cast<const char*>(b.data()), b.size());
        // QuickTime stores a Pascal string; ISO a C string.
        if (!s.empty() && uint8_t(s[0]) == s.size() - 1) s = s.substr(1);
        if (auto z = s.find('\0'); z != std::string::npos) s.resize(z);
        f.n.field("name", s, {}, ByteRange{p, len});
    }
    if (f.n.parent && f.n.parent->name == "mdia") c.handler = t;
}

void decodeElst(Ctx& c, FR& f) {
    f.full();
    auto count = f.u("entry_count", 4);
    unsigned rs = f.ver == 1 ? 20 : 12;
    if (!tableFits(c, f.n, f, count, rs)) count = f.left() / rs;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        uint64_t dur = f.ver == 1 ? f.r.u64be() : f.r.u32be();
        int64_t mt = f.ver == 1 ? f.r.s64be() : int64_t(f.r.s32be());
        auto ri = f.r.s16be();
        auto rf = f.r.u16be();
        f.row(i, p, std::format("segment_duration={} media_time={} rate={:g}", dur, mt, ri + rf / 65536.0));
    }
    moreNote(f, count);
}

void decodePairs(Ctx& c, FR& f, const char* a, const char* b, bool fullCount = true) {
    f.full();
    auto count = f.u("entry_count", 4);
    (void)fullCount;
    if (!tableFits(c, f.n, f, count, 8)) count = f.left() / 8;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        auto x = f.r.u32be();
        auto y = f.r.u32be();
        if (f.n.name == "ctts")
            f.row(i, p, std::format("{}={} {}={}", a, x, b, int32_t(y)));
        else
            f.row(i, p, std::format("{}={} {}={}", a, x, b, y));
    }
    moreNote(f, count);
}

void decodeU32List(Ctx& c, FR& f, const char* what, unsigned bytes) {
    f.full();
    auto count = f.u("entry_count", 4);
    if (!tableFits(c, f.n, f, count, bytes)) count = f.left() / bytes;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        auto v = f.r.uintBE(bytes);
        f.row(i, p, std::format("{}={}", what, v));
    }
    moreNote(f, count);
}

void decodeStsc(Ctx& c, FR& f) {
    f.full();
    auto count = f.u("entry_count", 4);
    if (!tableFits(c, f.n, f, count, 12)) count = f.left() / 12;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        auto fc = f.r.u32be();
        auto spc = f.r.u32be();
        auto sdi = f.r.u32be();
        f.row(i, p, std::format("first_chunk={} samples_per_chunk={} sample_description_index={}", fc, spc, sdi));
    }
    moreNote(f, count);
}

void decodeStsz(Ctx& c, FR& f) {
    f.full();
    auto ss = f.u("sample_size", 4);
    auto count = f.u("sample_count", 4);
    if (ss) return;
    if (!tableFits(c, f.n, f, count, 4)) count = f.left() / 4;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        auto v = f.r.u32be();
        f.row(i, p, std::format("size={}", v));
    }
    moreNote(f, count);
}

void decodeStz2(Ctx& c, FR& f) {
    f.full();
    f.skip(3);
    auto fs = f.u("field_size", 1);
    auto count = f.u("sample_count", 4);
    if (fs != 4 && fs != 8 && fs != 16) {
        addDiag(c, &f.n, "box-field-invalid", Severity::Error, "stz2 field size is not 4, 8 or 16",
                "Sample sizes cannot be read, so sample placement for this track is unknown.",
                {std::format("field_size {}", fs)});
        return;
    }
    uint64_t need = (count * fs + 7) / 8;
    if (need > f.left()) tableFits(c, f.n, f, need, 1);
}

void decodeSgpd(Ctx& c, FR& f) {
    f.full();
    auto gt = f.cc("grouping_type");
    uint64_t defLen = 0;
    if (f.ver == 1) defLen = f.u("default_length", 4);
    if (f.ver >= 2) f.u("default_sample_description_index", 4);
    auto count = f.u("entry_count", 4);
    if (!tableFits(c, f.n, f, count, f.ver == 1 && defLen ? defLen : 1)) return;
    uint64_t known = gt == "roll" || gt == "prol" ? 2 : (gt == "rap " || gt == "sync" || gt == "tele") ? 1 : 0;
    for (uint64_t i = 0; i < count && i < kMaxEntries && f.left(); ++i) {
        uint64_t len = defLen ? defLen : known;
        if (f.ver == 1 && !defLen) len = f.r.u32be();
        if (!len) break;
        auto p = f.pos();
        if (gt == "roll" || gt == "prol") {
            auto v = f.r.s16be();
            f.r.skip(len - 2);
            f.row(i, p, std::format("roll_distance={}", v));
        } else {
            auto b = f.r.bytes(len);
            f.row(i, p, std::format("{} bytes: {}", len, hexString(b, 16)));
        }
        if (!f.ok()) break;
    }
}

void decodeSbgp(Ctx& c, FR& f) {
    f.full();
    f.cc("grouping_type");
    if (f.ver == 1) f.u("grouping_type_parameter", 4);
    auto count = f.u("entry_count", 4);
    if (!tableFits(c, f.n, f, count, 8)) count = f.left() / 8;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        auto sc = f.r.u32be();
        auto gi = f.r.u32be();
        f.row(i, p, std::format("sample_count={} group_description_index={}", sc, gi));
    }
    moreNote(f, count);
}

void decodeTrefType(FR& f) {
    uint64_t i = 0;
    while (f.left() >= 4 && i < 1024) f.u(std::format("track_IDs[{}]", i++), 4);
}

void decodeChpl(FR& f) {
    f.full();
    if (f.ver == 1) f.skip(4);
    auto count = f.u("chapter_count", 1);
    for (uint64_t i = 0; i < count && f.left() >= 9; ++i) {
        auto p = f.pos();
        auto start = f.r.u64be();
        auto len = f.r.u8();
        auto title = f.r.str(len);
        f.row(i, p, std::format("start={:.3f}s title={}", double(start) / 1e7, title));
    }
}

void decodeTrex(FR& f) {
    f.full();
    f.u("track_ID", 4);
    f.u("default_sample_description_index", 4);
    f.u("default_sample_duration", 4);
    f.u("default_sample_size", 4);
    f.u("default_sample_flags", 4, {});
    if (f.ok()) {
        auto v = std::get<uint64_t>(f.n.fields.back().value);
        f.n.fields.back().display = std::format("0x{:08x}", v);
    }
}

void decodeTfhd(FR& f) {
    f.full();
    std::string fl;
    if (f.flags & 0x10000) fl += "duration-is-empty ";
    if (f.flags & 0x20000) fl += "default-base-is-moof";
    f.n.fields.back().note = fl;
    f.u("track_ID", 4);
    if (f.flags & 0x1) f.u("base_data_offset", 8);
    if (f.flags & 0x2) f.u("sample_description_index", 4);
    if (f.flags & 0x8) f.u("default_sample_duration", 4);
    if (f.flags & 0x10) f.u("default_sample_size", 4);
    if (f.flags & 0x20) {
        auto v = f.u("default_sample_flags", 4);
        if (f.ok()) f.n.fields.back().display = std::format("0x{:08x}", v);
    }
}

void decodeTrun(Ctx& c, FR& f) {
    f.full();
    auto count = f.u("sample_count", 4);
    if (f.flags & 0x1) f.s("data_offset", 4);
    if (f.flags & 0x4) {
        auto v = f.u("first_sample_flags", 4);
        if (f.ok()) f.n.fields.back().display = std::format("0x{:08x}", v);
    }
    unsigned rs = 0;
    for (uint32_t b : {0x100u, 0x200u, 0x400u, 0x800u})
        if (f.flags & b) rs += 4;
    if (!tableFits(c, f.n, f, count, rs)) count = rs ? f.left() / rs : 0;
    if (!rs) return;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        std::string t;
        if (f.flags & 0x100) t += std::format("duration={} ", f.r.u32be());
        if (f.flags & 0x200) t += std::format("size={} ", f.r.u32be());
        if (f.flags & 0x400) t += std::format("flags=0x{:08x} ", f.r.u32be());
        if (f.flags & 0x800) t += std::format("cto={}", f.ver ? int64_t(f.r.s32be()) : int64_t(f.r.u32be()));
        f.row(i, p, t);
    }
    moreNote(f, count);
}

void decodeSidx(Ctx& c, FR& f) {
    f.full();
    f.u("reference_ID", 4);
    f.u("timescale", 4);
    f.uv("earliest_presentation_time", 4);
    f.uv("first_offset", 4);
    f.skip(2);
    auto count = f.u("reference_count", 2);
    if (!tableFits(c, f.n, f, count, 12)) count = f.left() / 12;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto p = f.pos();
        auto a = f.r.u32be();
        auto d = f.r.u32be();
        auto s = f.r.u32be();
        f.row(i, p,
              std::format("type={} size={} duration={} starts_with_SAP={} SAP_type={}", a >> 31, a & 0x7fffffff, d,
                          s >> 31, (s >> 28) & 7));
    }
    moreNote(f, count);
}

void decodeTfra(Ctx& c, FR& f) {
    f.full();
    f.u("track_ID", 4);
    auto p = f.pos();
    auto v = f.r.u32be();
    unsigned lt = ((v >> 4) & 3) + 1, lr = ((v >> 2) & 3) + 1, ls = (v & 3) + 1;
    if (f.ok())
        f.n.field("length_sizes", uint64_t{v & 0x3f}, std::format("traf={} trun={} sample={}", lt, lr, ls),
                  ByteRange{p, 4});
    auto count = f.u("number_of_entry", 4);
    unsigned rs = (f.ver == 1 ? 16 : 8) + lt + lr + ls;
    if (!tableFits(c, f.n, f, count, rs)) count = f.left() / rs;
    for (uint64_t i = 0; i < count && i < kMaxEntries; ++i) {
        auto q = f.pos();
        uint64_t t = f.ver == 1 ? f.r.u64be() : f.r.u32be();
        uint64_t mo = f.ver == 1 ? f.r.u64be() : f.r.u32be();
        auto tn = f.r.uintBE(lt), rn = f.r.uintBE(lr), sn = f.r.uintBE(ls);
        f.row(i, q, std::format("time={} moof_offset={} traf={} trun={} sample={}", t, mo, tn, rn, sn));
    }
    moreNote(f, count);
}

void decodeEmsg(FR& f) {
    f.full();
    if (f.ver == 0) {
        f.cstr("scheme_id_uri");
        f.cstr("value");
        f.u("timescale", 4);
        f.u("presentation_time_delta", 4);
        f.u("event_duration", 4);
        f.u("id", 4);
    } else {
        f.u("timescale", 4);
        f.u("presentation_time", 8);
        f.u("event_duration", 4);
        f.u("id", 4);
        f.cstr("scheme_id_uri");
        f.cstr("value");
    }
    f.n.field("message_data_size", f.left(), {}, ByteRange{f.pos(), f.left()});
}

// --- codec configuration boxes ---------------------------------------------

void decodeAvcC(FR& f) {
    f.u("configurationVersion", 1);
    f.u("AVCProfileIndication", 1);
    f.u("profile_compatibility", 1);
    f.u("AVCLevelIndication", 1);
    auto p = f.pos();
    auto b = f.r.u8();
    if (f.ok()) f.n.field("lengthSizeMinusOne", uint64_t(b & 3), {}, ByteRange{p, 1});
    for (int kind = 0; kind < 2 && f.ok(); ++kind) {
        p = f.pos();
        auto cnt = kind == 0 ? f.r.u8() & 0x1f : f.r.u8();
        if (!f.ok()) break;
        const char* nm = kind == 0 ? "SPS" : "PPS";
        f.n.field(std::format("num{}", nm), uint64_t(cnt), {}, ByteRange{p, 1});
        for (uint64_t i = 0; i < cnt && f.ok(); ++i) {
            auto q = f.pos();
            auto len = f.r.u16be();
            auto d = f.r.bytes(len);
            if (!f.ok()) break;
            f.n.field(std::format("{}[{}]", nm, i), hexString(d, 32), std::format("{} bytes", len),
                      ByteRange{q, 2u + len});
        }
    }
}

void decodeHvcC(FR& f) {
    f.u("configurationVersion", 1);
    auto p = f.pos();
    auto b = f.r.u8();
    if (f.ok()) {
        f.n.field("general_profile_space", uint64_t(b >> 6), {}, ByteRange{p, 1});
        f.n.field("general_tier_flag", uint64_t((b >> 5) & 1), {}, ByteRange{p, 1});
        f.n.field("general_profile_idc", uint64_t(b & 0x1f), {}, ByteRange{p, 1});
    }
    f.u("general_profile_compatibility_flags", 4);
    f.u("general_constraint_indicator_flags", 6);
    f.u("general_level_idc", 1);
    f.skip(2);
    f.skip(1);
    p = f.pos();
    b = f.r.u8();
    if (f.ok()) f.n.field("chromaFormat", uint64_t(b & 3), {}, ByteRange{p, 1});
    p = f.pos();
    b = f.r.u8();
    if (f.ok()) f.n.field("bitDepthLuma", uint64_t((b & 7) + 8), {}, ByteRange{p, 1});
    p = f.pos();
    b = f.r.u8();
    if (f.ok()) f.n.field("bitDepthChroma", uint64_t((b & 7) + 8), {}, ByteRange{p, 1});
    f.u("avgFrameRate", 2);
    p = f.pos();
    b = f.r.u8();
    if (f.ok()) {
        f.n.field("numTemporalLayers", uint64_t((b >> 3) & 7), {}, ByteRange{p, 1});
        f.n.field("lengthSizeMinusOne", uint64_t(b & 3), {}, ByteRange{p, 1});
    }
    auto arrays = f.u("numOfArrays", 1);
    for (uint64_t a = 0; a < arrays && f.ok(); ++a) {
        auto t = f.r.u8() & 0x3f;
        auto cnt = f.r.u16be();
        for (unsigned i = 0; i < cnt && f.ok(); ++i) {
            auto q = f.pos();
            auto len = f.r.u16be();
            auto d = f.r.bytes(len);
            if (!f.ok()) break;
            const char* nm = t == 32 ? "VPS" : t == 33 ? "SPS" : t == 34 ? "PPS" : t == 39 || t == 40 ? "SEI" : "NAL";
            f.n.field(std::format("{}[{}]", nm, i), hexString(d, 32), std::format("{} bytes (type {})", len, t),
                      ByteRange{q, 2u + len});
        }
    }
}

void decodeAv1C(FR& f) {
    auto p = f.pos();
    auto b0 = f.r.u8(), b1 = f.r.u8(), b2 = f.r.u8();
    if (!f.ok()) return;
    f.n.field("version", uint64_t(b0 & 0x7f), {}, ByteRange{p, 1});
    f.n.field("seq_profile", uint64_t(b1 >> 5), {}, ByteRange{p + 1, 1});
    f.n.field("seq_level_idx_0", uint64_t(b1 & 0x1f), {}, ByteRange{p + 1, 1});
    f.n.field("seq_tier_0", uint64_t(b2 >> 7), {}, ByteRange{p + 2, 1});
    unsigned depth = (b2 & 0x40) ? ((b2 & 0x20) ? 12 : 10) : 8;
    f.n.field("bit_depth", uint64_t(depth), {}, ByteRange{p + 2, 1});
    f.n.field("monochrome", bool(b2 & 0x10), {}, ByteRange{p + 2, 1});
    f.n.field("chroma_subsampling_x", uint64_t((b2 >> 3) & 1), {}, ByteRange{p + 2, 1});
    f.n.field("chroma_subsampling_y", uint64_t((b2 >> 2) & 1), {}, ByteRange{p + 2, 1});
    f.n.field("chroma_sample_position", uint64_t(b2 & 3), {}, ByteRange{p + 2, 1});
    f.u("initial_presentation_delay", 1);
    if (f.left()) f.n.field("configOBUs_size", f.left(), {}, ByteRange{f.pos(), f.left()});
}

void decodeVpcC(FR& f) {
    f.full();
    f.u("profile", 1);
    f.u("level", 1);
    auto p = f.pos();
    auto b = f.r.u8();
    if (f.ok()) {
        f.n.field("bitDepth", uint64_t(b >> 4), {}, ByteRange{p, 1});
        f.n.field("chromaSubsampling", uint64_t((b >> 1) & 7), {}, ByteRange{p, 1});
        f.n.field("videoFullRangeFlag", bool(b & 1), {}, ByteRange{p, 1});
    }
    f.u("colourPrimaries", 1);
    f.u("transferCharacteristics", 1);
    f.u("matrixCoefficients", 1);
    f.u("codecInitializationDataSize", 2);
}

void decodeDovi(FR& f) {
    f.u("dv_version_major", 1);
    f.u("dv_version_minor", 1);
    auto p = f.pos();
    auto v = f.r.u16be();
    if (!f.ok()) return;
    f.n.field("dv_profile", uint64_t(v >> 9), {}, ByteRange{p, 2});
    f.n.field("dv_level", uint64_t((v >> 3) & 0x3f), {}, ByteRange{p, 2});
    f.n.field("rpu_present_flag", bool(v & 4), {}, ByteRange{p, 2});
    f.n.field("el_present_flag", bool(v & 2), {}, ByteRange{p, 2});
    f.n.field("bl_present_flag", bool(v & 1), {}, ByteRange{p, 2});
    p = f.pos();
    auto b = f.r.u8();
    if (f.ok()) f.n.field("dv_bl_signal_compatibility_id", uint64_t(b >> 4), {}, ByteRange{p, 1});
}

uint64_t descLen(Reader& r) {
    uint64_t len = 0;
    for (int i = 0; i < 4; ++i) {
        auto b = r.u8();
        len = (len << 7) | (b & 0x7f);
        if (!(b & 0x80)) break;
    }
    return len;
}

void decodeEsds(FR& f) {
    f.full();
    // Walk the descriptor chain: ES_Descriptor(3) > DecoderConfig(4) > DecSpecificInfo(5).
    int guard = 0;
    while (f.left() >= 2 && f.ok() && guard++ < 16) {
        auto p = f.pos();
        auto tag = f.r.u8();
        auto len = descLen(f.r);
        auto bodyStart = f.pos();
        if (!f.ok()) break;
        f.n.field(std::format("descriptor_tag_{}", tag), len, std::format("tag {} length {}", tag, len),
                  ByteRange{p, bodyStart - p + len});
        if (tag == 3) {
            f.u("ES_ID", 2);
            auto fl = f.r.u8();
            if (fl & 0x80) f.skip(2);
            if (fl & 0x40) f.skip(f.r.u8());
            if (fl & 0x20) f.skip(2);
        } else if (tag == 4) {
            auto oti = f.u("objectTypeIndication", 1);
            const char* nm = oti == 0x40 ? "MPEG-4 Audio" : oti == 0x6B || oti == 0x69 ? "MPEG-1/2 Audio Layer 3"
                             : oti == 0x66 || oti == 0x67 || oti == 0x68 ? "MPEG-2 AAC"
                             : oti == 0x20 ? "MPEG-4 Visual" : oti == 0xA5 ? "AC-3" : oti == 0xA6 ? "E-AC-3"
                             : oti == 0xAD ? "Opus" : "";
            if (f.ok()) f.n.fields.back().note = nm;
            auto q = f.pos();
            auto st = f.r.u8();
            if (f.ok()) f.n.field("streamType", uint64_t(st >> 2), {}, ByteRange{q, 1});
            f.u("bufferSizeDB", 3);
            f.u("maxBitrate", 4);
            f.u("avgBitrate", 4);
        } else if (tag == 5) {
            auto b = f.r.bytes(len);
            if (!f.ok()) break;
            f.n.field("DecoderSpecificInfo", hexString(b, 32), std::format("{} bytes", len), ByteRange{bodyStart, len});
            BitReader br(b);
            auto aot = br.bits(5);
            if (aot == 31) aot = 32 + br.bits(6);
            auto fi = br.bits(4);
            uint64_t rate = 0;
            static const uint32_t kRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                              22050, 16000, 12000, 11025, 8000,  7350};
            if (fi == 15) rate = br.bits(24);
            else if (fi < 13) rate = kRates[fi];
            auto ch = br.bits(4);
            if (br.ok()) {
                f.n.field("audioObjectType", aot, {}, ByteRange{bodyStart, 1});
                f.n.field("samplingFrequency", rate, {}, ByteRange{bodyStart, std::min<uint64_t>(len, 2)});
                f.n.field("channelConfiguration", ch, {}, ByteRange{bodyStart + 1, std::min<uint64_t>(len - 1, 1)});
            }
            break;
        } else {
            f.skip(len);
        }
    }
}

void decodeDOps(FR& f) {
    f.u("Version", 1);
    f.u("OutputChannelCount", 1);
    f.u("PreSkip", 2);
    f.u("InputSampleRate", 4);
    f.s("OutputGain", 2);
    f.u("ChannelMappingFamily", 1);
}

void decodeDfLa(FR& f) {
    f.full();
    while (f.left() >= 4 && f.ok()) {
        auto p = f.pos();
        auto h = f.r.u32be();
        bool last = h >> 31;
        unsigned type = (h >> 24) & 0x7f;
        uint32_t len = h & 0xffffff;
        if (type == 0 && len >= 18) {
            auto b = f.r.bytes(len);
            if (!f.ok()) break;
            BitReader br(b);
            f.n.field("min_blocksize", br.bits(16), {}, ByteRange{p + 4, 2});
            f.n.field("max_blocksize", br.bits(16), {}, ByteRange{p + 6, 2});
            br.skip(48);
            f.n.field("sample_rate", br.bits(20), {}, ByteRange{p + 14, 3});
            f.n.field("channels", br.bits(3) + 1, {}, ByteRange{p + 16, 1});
            f.n.field("bits_per_sample", br.bits(5) + 1, {}, ByteRange{p + 16, 2});
            f.n.field("total_samples", br.bits(36), {}, ByteRange{p + 17, 5});
        } else {
            f.n.field(std::format("metadata_block_{}", type), uint64_t{len}, std::format("type {} {} bytes", type, len),
                      ByteRange{p, 4ull + len});
            f.skip(len);
        }
        if (last) break;
    }
}

const char* kAcmod[] = {"1+1", "1/0", "2/0", "3/0", "2/1", "3/1", "2/2", "3/2"};

void decodeDac3(FR& f) {
    auto p = f.pos();
    auto v = f.r.u24be();
    if (!f.ok()) return;
    ByteRange r{p, 3};
    f.n.field("fscod", uint64_t(v >> 22), {}, r);
    f.n.field("bsid", uint64_t((v >> 17) & 0x1f), {}, r);
    f.n.field("bsmod", uint64_t((v >> 14) & 7), {}, r);
    f.n.field("acmod", uint64_t((v >> 11) & 7), kAcmod[(v >> 11) & 7], r);
    f.n.field("lfeon", bool((v >> 10) & 1), {}, r);
    f.n.field("bit_rate_code", uint64_t((v >> 5) & 0x1f), {}, r);
}

void decodeDec3(FR& f) {
    auto p = f.pos();
    auto v = f.r.u16be();
    if (!f.ok()) return;
    f.n.field("data_rate", uint64_t(v >> 3), std::format("{} kbit/s", v >> 3), ByteRange{p, 2});
    f.n.field("num_ind_sub", uint64_t((v & 7) + 1), {}, ByteRange{p, 2});
    p = f.pos();
    auto s = f.r.u24be();
    if (!f.ok()) return;
    ByteRange r{p, 3};
    f.n.field("fscod", uint64_t(s >> 22), {}, r);
    f.n.field("bsid", uint64_t((s >> 17) & 0x1f), {}, r);
    f.n.field("bsmod", uint64_t((s >> 12) & 0x1f), {}, r);
    f.n.field("acmod", uint64_t((s >> 9) & 7), kAcmod[(s >> 9) & 7], r);
    f.n.field("lfeon", bool((s >> 8) & 1), {}, r);
    f.n.field("num_dep_sub", uint64_t((s >> 1) & 0xf), {}, r);
}

void decodeColr(FR& f) {
    auto t = f.cc("colour_type");
    if (t == "nclx" || t == "nclc") {
        f.u("colour_primaries", 2);
        f.u("transfer_characteristics", 2);
        f.u("matrix_coefficients", 2);
        if (t == "nclx") {
            auto p = f.pos();
            auto b = f.r.u8();
            if (f.ok()) f.n.field("full_range_flag", bool(b >> 7), {}, ByteRange{p, 1});
        }
    } else if (t == "prof" || t == "rICC") {
        f.n.field("icc_profile_size", f.left(), {}, ByteRange{f.pos(), f.left()});
    }
}

void decodeMdcv(FR& f) {
    for (int i = 0; i < 3; ++i) {
        f.u(std::format("display_primaries_x[{}]", i), 2);
        f.u(std::format("display_primaries_y[{}]", i), 2);
    }
    f.u("white_point_x", 2);
    f.u("white_point_y", 2);
    auto mx = f.u("max_display_mastering_luminance", 4);
    if (f.ok()) f.n.fields.back().note = std::format("{:g} cd/m2", mx / 10000.0);
    auto mn = f.u("min_display_mastering_luminance", 4);
    if (f.ok()) f.n.fields.back().note = std::format("{:g} cd/m2", mn / 10000.0);
}

void decodeChan(FR& f) {
    if (f.n.name == "chan") f.full();
    auto tag = f.u("mChannelLayoutTag", 4);
    if (f.ok()) f.n.fields.back().display = std::format("0x{:08x} ({} channels)", tag, tag & 0xffff);
    f.u("mChannelBitmap", 4);
    f.u("mNumberChannelDescriptions", 4);
}

// --- sample entries --------------------------------------------------------

enum class Entry { Video, Audio, Tx3g, Text, Wvtt, Stpp, C608, Tmcd, Meta, Generic, Unknown };

Entry entryKind(std::string_view t, std::string_view handler) {
    static const std::unordered_set<std::string_view> kVideo = {
        "avc1", "avc2", "avc3", "avc4", "hvc1", "hev1", "dvh1", "dvhe", "dva1", "dvav", "av01", "vp08", "vp09",
        "mp4v", "encv", "jpeg", "mjpa", "mjpb", "apch", "apcn", "apcs", "apco", "ap4h", "ap4x", "s263", "h263",
        "rle ", "raw ", "2vuy", "yuv2", "v210", "dvc ", "dvcp", "dv5n", "dv5p", "xdvc", "mx5p", "AVdn", "AVdh",
        "vvc1", "vvi1", "png ", "tiff", "gif ", "SVQ1", "SVQ3", "cvid", "avs3", "mp2v"};
    static const std::unordered_set<std::string_view> kAudio = {
        "mp4a", "ac-3", "ec-3", "ac-4", "Opus", "fLaC", "ipcm", "fpcm", "lpcm", "sowt", "twos", "in24", "in32",
        "fl32", "fl64", "raw ", "alac", "samr", "sawb", "enca", "mha1", "mhm1", "dtsc", "dtsh", "dtsl", "dtse",
        "ulaw", "alaw", ".mp3", "ima4", "MAC3", "MAC6", "QDM2", "Qclp", "mlpa", "NONE"};
    if (handler == "vide" && t != "tmcd") return Entry::Video;
    if (handler == "soun") return Entry::Audio;
    if (t == "tx3g") return Entry::Tx3g;
    if (t == "text") return Entry::Text;
    if (t == "wvtt") return Entry::Wvtt;
    if (t == "stpp") return Entry::Stpp;
    if (t == "c608" || t == "c708") return Entry::C608;
    if (t == "tmcd") return Entry::Tmcd;
    if (t == "mett" || t == "metx" || t == "mebx" || t == "urim") return Entry::Meta;
    if (kVideo.contains(t)) return Entry::Video;
    if (kAudio.contains(t)) return Entry::Audio;
    if (handler == "subt" || handler == "sbtl" || handler == "text" || handler == "clcp" || handler == "meta" ||
        handler == "hint")
        return Entry::Generic;
    return Entry::Unknown;
}

void decodeSampleEntry(Ctx& c, Node& n, uint64_t payload, uint64_t end, int depth) {
    FR f(*c.src, n, payload, end);
    auto kind = entryKind(n.name, c.handler);
    if (kind == Entry::Unknown) {
        n.field("payload_size", end - payload);
        return;
    }
    f.skip(6);
    f.u("data_reference_index", 2);
    switch (kind) {
    case Entry::Video: {
        f.skip(16);
        f.u("width", 2);
        f.u("height", 2);
        f.fixed("horizresolution", 4, 16);
        f.fixed("vertresolution", 4, 16);
        f.skip(4);
        f.u("frame_count", 2);
        auto p = f.pos();
        auto len = f.r.u8();
        auto nm = f.r.str(31);
        if (f.ok()) n.field("compressorname", nm.substr(0, std::min<size_t>(len, nm.size())), {}, ByteRange{p, 32});
        f.u("depth", 2);
        f.skip(2);
        break;
    }
    case Entry::Audio: {
        auto ver = f.u("version", 2);
        f.u("revision_level", 2);
        f.cc("vendor");
        f.u("channelcount", 2);
        f.u("samplesize", 2);
        f.s("compression_id", 2);
        f.u("packet_size", 2);
        f.fixed("samplerate", 4, 16);
        // QuickTime sound description versions 1 and 2 extend the ISO layout.
        if (ver == 1 && f.left() >= 16) {
            f.u("samples_per_packet", 4);
            f.u("bytes_per_packet", 4);
            f.u("bytes_per_frame", 4);
            f.u("bytes_per_sample", 4);
        } else if (ver == 2 && f.left() >= 36) {
            f.u("sizeOfStructOnly", 4);
            auto p = f.pos();
            auto sr = f.r.f64be();
            if (f.ok()) n.field("audioSampleRate", sr, std::format("{:g}", sr), ByteRange{p, 8});
            f.u("numAudioChannels", 4);
            f.skip(4);
            f.u("constBitsPerChannel", 4);
            auto fl = f.u("formatSpecificFlags", 4);
            if (f.ok()) n.fields.back().display = std::format("0x{:08x}", fl);
            f.u("constBytesPerAudioPacket", 4);
            f.u("constLPCMFramesPerAudioPacket", 4);
        }
        break;
    }
    case Entry::Tx3g:
        f.u("displayFlags", 4);
        f.s("horizontal_justification", 1);
        f.s("vertical_justification", 1);
        f.u("background_color_rgba", 4);
        f.skip(8);  // BoxRecord
        f.skip(12); // StyleRecord
        break;
    case Entry::Text:
        n.field("payload_size", end - payload);
        return;  // QuickTime text descriptions have a variable layout with no child boxes
    case Entry::Wvtt: break;
    case Entry::Stpp:
        f.cstr("namespace");
        f.cstr("schema_location");
        f.cstr("auxiliary_mime_types");
        break;
    case Entry::C608: break;
    case Entry::Tmcd: {
        f.skip(4);
        auto fl = f.u("flags", 4);
        if (f.ok())
            n.fields.back().note = std::format("{}{}{}", fl & 1 ? "drop-frame " : "", fl & 2 ? "24h-max " : "",
                                               fl & 8 ? "counter" : "");
        f.u("timescale", 4);
        f.u("frame_duration", 4);
        f.u("number_of_frames", 1);
        f.skip(1);
        break;
    }
    case Entry::Meta:
        if (n.name == "mett" || n.name == "metx") {
            f.cstr(n.name == "mett" ? "content_encoding" : "content_encoding");
            f.cstr(n.name == "mett" ? "mime_format" : "namespace");
        }
        break;
    case Entry::Generic:
    case Entry::Unknown: break;
    }
    if (!f.ok()) {
        n.truncated = true;
        addDiag(c, &n, "sample-entry-truncated", Severity::Error,
                std::format("Sample entry '{}' is too short", n.name),
                "The sample description ends before its fixed fields do, so decoders cannot be configured "
                "for this track.");
        return;
    }
    if (f.pos() + 8 <= end) parseChildren(c, n, f.pos(), end, depth + 1);
}

void decodeMeta(Ctx& c, FR& f, uint64_t end, int depth) {
    // QuickTime 'meta' is a plain container; ISO 'meta' is a full box. Tell
    // them apart by where the hdlr header lands.
    auto b = c.src->view(f.pos(), 8);
    bool qt = b.size() == 8 && std::string_view(reinterpret_cast<const char*>(b.data() + 4), 4) == "hdlr";
    if (!qt) f.full();
    if (f.ok()) parseChildren(c, f.n, f.pos(), end, depth + 1);
}

void decodeKeys(FR& f) {
    f.full();
    auto count = f.u("entry_count", 4);
    for (uint64_t i = 0; i < count && i < 4096 && f.left() >= 8; ++i) {
        auto p = f.pos();
        auto sz = f.r.u32be();
        auto ns = f.r.u32be();
        if (sz < 8 || sz - 8 > f.left()) break;
        auto k = f.r.str(sz - 8);
        f.n.field(std::format("key[{}]", i + 1), k, std::format("{} ({})", k, fourccText(ns)), ByteRange{p, sz});
    }
}

void decodeData(FR& f) {
    auto p = f.pos();
    auto t = f.r.u32be();
    if (!f.ok()) return;
    uint32_t type = t & 0xffffff;
    f.n.field("type", uint64_t{type}, {}, ByteRange{p, 4});
    f.u("locale", 4);
    auto vp = f.pos();
    auto len = f.left();
    std::string item = f.n.parent ? f.n.parent->name : "";
    if (type == 1 || type == 2 || type == 4 || type == 5) {
        f.rest("value");
    } else if ((type == 0 || type == 21) && (item == "trkn" || item == "disk") && len >= 6) {
        f.r.skip(2);
        auto a = f.r.u16be();
        auto b = f.r.u16be();
        f.n.field("value", std::format("{}/{}", a, b), {}, ByteRange{vp, len});
    } else if ((type == 21 || type == 22 || type == 0) && len >= 1 && len <= 8) {
        auto v = f.r.uintBE(unsigned(len));
        if (type == 21) {
            int64_t s = len == 8 ? int64_t(v) : int64_t(v << (64 - len * 8)) >> (64 - len * 8);
            f.n.field("value", s, {}, ByteRange{vp, len});
        } else {
            f.n.field("value", v, {}, ByteRange{vp, len});
        }
    } else if (type == 13 || type == 14 || type == 27) {
        f.n.field("value", std::format("{} image, {} bytes", type == 14 ? "PNG" : type == 27 ? "BMP" : "JPEG", len),
                  {}, ByteRange{vp, len});
    } else {
        f.n.field("value_size", len, {}, ByteRange{vp, len});
    }
}

}  // namespace

uint64_t fieldU(const Node* n, std::string_view name, uint64_t def) {
    if (!n) return def;
    auto* f = n->findField(name);
    if (!f) return def;
    if (auto* u = std::get_if<uint64_t>(&f->value)) return *u;
    if (auto* s = std::get_if<int64_t>(&f->value)) return uint64_t(*s);
    if (auto* d = std::get_if<double>(&f->value)) return uint64_t(*d);
    return def;
}

int64_t fieldS(const Node* n, std::string_view name, int64_t def) {
    if (!n) return def;
    auto* f = n->findField(name);
    if (!f) return def;
    if (auto* s = std::get_if<int64_t>(&f->value)) return *s;
    if (auto* u = std::get_if<uint64_t>(&f->value)) return int64_t(*u);
    return def;
}

std::string fieldStr(const Node* n, std::string_view name) {
    if (!n) return {};
    auto* f = n->findField(name);
    if (!f) return {};
    if (auto* s = std::get_if<std::string>(&f->value)) return *s;
    return f->display;
}

void decodeBox(Ctx& c, Node& n, uint64_t payload, uint64_t end, int depth) {
    const std::string& t = n.name;
    const std::string parent = n.parent ? n.parent->name : "";
    FR f(*c.src, n, payload, end);

    if (parent == "stsd") return decodeSampleEntry(c, n, payload, end, depth);
    if (parent == "tref") return decodeTrefType(f);

    if (t == "ftyp" || t == "styp") decodeFtyp(f);
    else if (t == "mvhd") decodeMvhd(f);
    else if (t == "tkhd") decodeTkhd(f);
    else if (t == "mdhd") decodeMdhd(f);
    else if (t == "hdlr") decodeHdlr(c, f);
    else if (t == "elst") decodeElst(c, f);
    else if (t == "stts") decodePairs(c, f, "sample_count", "sample_delta");
    else if (t == "ctts") decodePairs(c, f, "sample_count", "sample_offset");
    else if (t == "stss" || t == "stps") decodeU32List(c, f, "sample_number", 4);
    else if (t == "stco") decodeU32List(c, f, "chunk_offset", 4);
    else if (t == "co64") decodeU32List(c, f, "chunk_offset", 8);
    else if (t == "stsc") decodeStsc(c, f);
    else if (t == "stsz") decodeStsz(c, f);
    else if (t == "stz2") decodeStz2(c, f);
    else if (t == "sgpd") decodeSgpd(c, f);
    else if (t == "sbgp") decodeSbgp(c, f);
    else if (t == "stsd" || t == "dref") {
        f.full();
        f.u("entry_count", 4);
        if (f.ok()) parseChildren(c, n, f.pos(), end, depth + 1);
    } else if (t == "url " || t == "urn ") {
        f.full();
        if (f.flags & 1) n.fields.back().note = "media data in this file";
        if (f.left()) f.cstr("location");
    } else if (t == "meta") decodeMeta(c, f, end, depth);
    else if (t == "keys") decodeKeys(f);
    else if (t == "data" && parent != "udta") decodeData(f);
    else if ((t == "mean" || t == "name") && n.parent && n.parent->parent && n.parent->parent->name == "ilst") {
        f.full();
        f.rest("value");
    } else if (t == "name" && parent == "udta") f.rest("value");
    else if (parent == "udta" && t.starts_with("\xC2\xA9")) {
        // QuickTime international text: length, language, text.
        auto len = f.u("text_length", 2);
        f.u("language_code", 2);
        if (f.ok() && len <= f.left()) {
            auto p = f.pos();
            n.field("value", f.r.str(len), {}, ByteRange{p, len});
        }
    } else if (t == "chpl") decodeChpl(f);
    else if (t == "elng") {
        f.full();
        f.cstr("extended_language");
    } else if (t == "kind") {
        f.full();
        f.cstr("schemeURI");
        f.cstr("value");
    } else if (t == "mehd") {
        f.full();
        f.uv("fragment_duration", 4);
    } else if (t == "trex") decodeTrex(f);
    else if (t == "mfhd") {
        f.full();
        f.u("sequence_number", 4);
    } else if (t == "tfhd") decodeTfhd(f);
    else if (t == "tfdt") {
        f.full();
        f.uv("baseMediaDecodeTime", 4);
    } else if (t == "trun") decodeTrun(c, f);
    else if (t == "sidx") decodeSidx(c, f);
    else if (t == "tfra") decodeTfra(c, f);
    else if (t == "mfro") {
        f.full();
        f.u("size", 4);
    } else if (t == "emsg") decodeEmsg(f);
    else if (t == "prft") {
        f.full();
        f.u("reference_track_ID", 4);
        f.u("ntp_timestamp", 8);
        f.uv("media_time", 4);
    } else if (t == "cslg") {
        f.full();
        for (auto* nm : {"compositionToDTSShift", "leastDecodeToDisplayDelta", "greatestDecodeToDisplayDelta",
                         "compositionStartTime", "compositionEndTime"})
            f.s(nm, f.ver ? 8 : 4);
    } else if (t == "sdtp") {
        f.full();
        n.field("sample_count", f.left());
    } else if (t == "vmhd") {
        f.full();
        f.u("graphicsmode", 2);
        f.u("opcolor_r", 2);
        f.u("opcolor_g", 2);
        f.u("opcolor_b", 2);
    } else if (t == "smhd") {
        f.full();
        f.fixed("balance", 2, 8, true);
    } else if (t == "nmhd" || t == "sthd" || t == "hmhd") f.full();
    else if (t == "avcC") decodeAvcC(f);
    else if (t == "hvcC") decodeHvcC(f);
    else if (t == "av1C") decodeAv1C(f);
    else if (t == "vpcC") decodeVpcC(f);
    else if (t == "dvcC" || t == "dvvC" || t == "dvwC") decodeDovi(f);
    else if (t == "esds") decodeEsds(f);
    else if (t == "dOps") decodeDOps(f);
    else if (t == "dfLa") decodeDfLa(f);
    else if (t == "dac3") decodeDac3(f);
    else if (t == "dec3") decodeDec3(f);
    else if (t == "colr") decodeColr(f);
    else if (t == "pasp") {
        f.u("hSpacing", 4);
        f.u("vSpacing", 4);
    } else if (t == "clap") {
        for (auto* nm : {"cleanApertureWidthN", "cleanApertureWidthD", "cleanApertureHeightN",
                         "cleanApertureHeightD", "horizOffN", "horizOffD", "vertOffN", "vertOffD"})
            f.u(nm, 4);
    } else if (t == "mdcv") decodeMdcv(f);
    else if (t == "clli" || t == "CoLL") {
        if (t == "CoLL") f.full();
        f.u("max_content_light_level", 2);
        f.u("max_pic_average_light_level", 2);
    } else if (t == "SmDm") {
        f.full();
        decodeMdcv(f);
    } else if (t == "btrt") {
        f.u("bufferSizeDB", 4);
        f.u("maxBitrate", 4);
        f.u("avgBitrate", 4);
    } else if (t == "chan") decodeChan(f);
    else if (t == "pcmC") {
        f.full();
        auto fl = f.u("format_flags", 1);
        if (f.ok()) n.fields.back().note = fl & 1 ? "little endian" : "big endian";
        f.u("PCM_sample_size", 1);
    } else if (t == "fiel") {
        f.u("fields", 1);
        f.u("detail", 1);
    } else if (t == "gama") f.fixed("gamma", 4, 16);
    else if (t == "frma") f.cc("data_format");
    else if (t == "schm") {
        f.full();
        f.cc("scheme_type");
        f.u("scheme_version", 4);
    } else if (t == "tenc") {
        f.full();
        f.skip(2);
        f.u("default_isProtected", 1);
        f.u("default_Per_Sample_IV_Size", 1);
        auto p = f.pos();
        auto kid = f.r.bytes(16);
        if (f.ok()) n.field("default_KID", hexString(kid, 16), {}, ByteRange{p, 16});
    } else if (t == "pssh") {
        f.full();
        auto p = f.pos();
        auto sys = f.r.bytes(16);
        if (f.ok()) n.field("SystemID", hexString(sys, 16), {}, ByteRange{p, 16});
        if (f.ver > 0) {
            auto k = f.u("KID_count", 4);
            f.skip(k * 16);
        }
        f.u("DataSize", 4);
    } else if (t == "tcmi" || t == "gmin") {
        f.full();
    } else if (t == "mdat" || t == "free" || t == "skip" || t == "wide" || t == "junk" || t == "pnot") {
        n.field("payload_size", end - payload, {}, ByteRange{payload, end - payload});
    } else if (t == "pdin" || t == "uuid" || t == "saiz" || t == "saio" || t == "senc" || t == "iloc" ||
               t == "pitm" || t == "iinf" || t == "iref" || t == "idat") {
        n.field("payload_size", end - payload);
    }
    // Unknown boxes stay plain nodes with no fields.

    if (!f.ok() && !n.truncated) {
        n.truncated = true;
        addDiag(c, &n, "box-payload-short", Severity::Error, std::format("Box '{}' is shorter than its fields", t),
                "The box ends before the fields its type requires, so the values that follow are missing and "
                "anything derived from them is unreliable.",
                {std::format("payload {} bytes at offset {}", end - payload, payload)});
    }
}

}  // namespace strata::isobmff
