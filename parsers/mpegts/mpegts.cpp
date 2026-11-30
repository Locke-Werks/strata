// MPEG transport stream parser: 188-byte TS, 192-byte M2TS/BDAV (4-byte
// arrival timestamp prefix) and 204-byte TS (16 trailing Reed-Solomon bytes).
//
// One linear pass reads every packet header and the few payload bytes that
// carry PSI sections and PES headers; elementary stream payload is skipped.
// Packets are never materialized during parse: each PID becomes a lazy group
// whose expansion builds bounded, themselves lazy, chunks of packet nodes by
// re-reading the file from a recorded chunk start.
#include <algorithm>
#include <array>
#include <compare>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "../parsers.hpp"

namespace strata {
namespace {

constexpr uint16_t kNullPid = 0x1FFF;
constexpr uint64_t kChunk = 1000;      // packets per lazy chunk
constexpr size_t kMaxOffsets = 5;      // first offsets kept per diagnostic
constexpr size_t kMaxEitNodes = 16;    // EIT sections decoded in full
constexpr int64_t k33 = int64_t{1} << 33;

struct Layout {
    uint64_t stride = 188;
    uint64_t prefix = 0;  // bytes before the sync byte (M2TS timecode)
    uint64_t firstSync = 0;
    bool found = false;
};

uint8_t byteAt(const ByteSource& s, uint64_t off) {
    auto v = s.view(off, 1);
    return v.empty() ? 0 : v[0];
}

// Counts consecutive sync bytes at the stride starting from `pos`.
int syncRun(const ByteSource& s, uint64_t pos, uint64_t stride, int want) {
    int n = 0;
    while (n < want && pos < s.size() && byteAt(s, pos) == 0x47) {
        ++n;
        pos += stride;
    }
    return n;
}

// Finds the packet layout. A layout is accepted when the sync byte repeats at
// its stride for every packet that fits, up to `want`.
Layout detect(const ByteSource& s, uint64_t searchLimit, int want) {
    static constexpr std::array<std::pair<uint64_t, uint64_t>, 3> kinds{{{188, 0}, {192, 4}, {204, 0}}};
    Layout best;
    int bestRun = 0;
    uint64_t lim = std::min<uint64_t>(searchLimit, s.size());
    auto head = s.view(0, lim);
    for (uint64_t o = 0; o < head.size(); ++o) {
        if (head[o] != 0x47) continue;
        for (auto [stride, prefix] : kinds) {
            if (o < prefix) continue;
            uint64_t fits = (s.size() - (o - prefix)) / stride;
            if (fits == 0) fits = 1;  // a lone truncated packet still identifies the format
            int need = static_cast<int>(std::min<uint64_t>(fits, static_cast<uint64_t>(want)));
            int run = syncRun(s, o, stride, want);
            if (run >= need && run > bestRun) {
                bestRun = run;
                best = {stride, prefix, o, true};
            }
        }
        if (best.found) return best;
    }
    return best;
}

// Next sync position at or after `from` that is followed by another sync one
// stride later (or by end of file), so a stray 0x47 in garbage is not taken.
uint64_t resync(const ByteSource& s, uint64_t from, const Layout& L) {
    const uint64_t size = s.size();
    uint64_t q = std::max(from, L.prefix);
    while (q < size) {
        auto blk = s.view(q, 64 * 1024);
        if (blk.empty()) break;
        for (size_t i = 0; i < blk.size(); ++i) {
            if (blk[i] != 0x47) continue;
            uint64_t p = q + i;
            if (p + L.stride >= size || byteAt(s, p + L.stride) == 0x47) return p;
        }
        q += blk.size();
    }
    return size;
}

std::string hex(uint64_t v, int w = 2) { return std::format("0x{:0{}X}", v, w); }

uint32_t crc32mpeg(const uint8_t* d, size_t n) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i << 24;
            for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) crc = (crc << 8) ^ table[((crc >> 24) ^ d[i]) & 0xFF];
    return crc;
}

int64_t wrapDelta(int64_t raw, int64_t prev) {
    int64_t d = (raw - prev) % k33;
    if (d < 0) d += k33;
    if (d >= k33 / 2) d -= k33;
    return d;
}

// A reassembled PSI section with the file location of each of its pieces, so
// fields can still point at their bytes when a section spans packets.
struct Section {
    std::vector<uint8_t> d;
    struct Seg { uint64_t at, file, len; };
    std::vector<Seg> segs;
    uint16_t pid = 0;

    [[nodiscard]] size_t size() const { return d.size(); }
    [[nodiscard]] uint8_t u8(size_t i) const { return i < d.size() ? d[i] : 0; }
    [[nodiscard]] uint32_t u16(size_t i) const { return (uint32_t{u8(i)} << 8) | u8(i + 1); }
    [[nodiscard]] uint32_t u24(size_t i) const { return (u16(i) << 8) | u8(i + 2); }
    [[nodiscard]] uint32_t u32(size_t i) const { return (u16(i) << 16) | u16(i + 2); }
    [[nodiscard]] std::string str(size_t i, size_t n) const {
        std::string out;
        for (size_t k = 0; k < n && i + k < d.size(); ++k) out.push_back(static_cast<char>(d[i + k]));
        return out;
    }
    [[nodiscard]] uint64_t fileOf(size_t i) const {
        for (const auto& s : segs)
            if (i >= s.at && i < s.at + s.len) return s.file + (i - s.at);
        return segs.empty() ? 0 : segs.back().file + segs.back().len;
    }
    [[nodiscard]] std::optional<ByteRange> range(size_t i, size_t n) const {
        if (n == 0 || i + n > d.size()) return std::nullopt;
        for (const auto& s : segs)
            if (i >= s.at && i + n <= s.at + s.len) return ByteRange{s.file + (i - s.at), n};
        return std::nullopt;
    }
    // Spans the first to last byte; may include packet headers in between.
    [[nodiscard]] ByteRange span(size_t i, size_t n) const {
        if (n == 0 || d.empty()) return {fileOf(i), 0};
        size_t last = std::min(i + n, d.size()) - 1;
        uint64_t a = fileOf(i), b = fileOf(last) + 1;
        return {a, b > a ? b - a : 0};
    }
};

// Text in DVB SI strings may start with a character table selector; the
// default table is close enough to Latin-1 for display.
std::string dvbText(const Section& s, size_t i, size_t n) {
    std::string raw = s.str(i, n);
    if (!raw.empty()) {
        auto c = static_cast<uint8_t>(raw[0]);
        if (c == 0x10 && raw.size() >= 3) raw.erase(0, 3);
        else if (c == 0x1F && raw.size() >= 2) raw.erase(0, 2);
        else if (c < 0x20) raw.erase(0, 1);
    }
    std::string out;
    for (unsigned char ch : raw) {
        if (ch >= 0x20 && ch < 0x7F) out.push_back(static_cast<char>(ch));
        else if (ch >= 0xA0) {
            out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else if (ch == 0x8A) out.push_back('\n');
    }
    return out;
}

std::string lang3(const Section& s, size_t i) {
    std::string l;
    for (size_t k = 0; k < 3; ++k) {
        char c = static_cast<char>(s.u8(i + k));
        if (c >= 0x20 && c < 0x7F) l.push_back(c);
    }
    return l;
}

int bcd(uint8_t b) { return (b >> 4) * 10 + (b & 0x0F); }

std::string utcTime(const Section& s, size_t i) {
    uint32_t mjd = s.u16(i);
    if (mjd == 0xFFFF) return "undefined";
    int yp = static_cast<int>((mjd - 15078.2) / 365.25);
    int mp = static_cast<int>((mjd - 14956.1 - static_cast<int>(yp * 365.25)) / 30.6001);
    int day = static_cast<int>(mjd - 14956 - static_cast<int>(yp * 365.25) - static_cast<int>(mp * 30.6001));
    int k = (mp == 14 || mp == 15) ? 1 : 0;
    int year = yp + k + 1900, month = mp - 1 - k * 12;
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC", year, month, day, bcd(s.u8(i + 2)),
                       bcd(s.u8(i + 3)), bcd(s.u8(i + 4)));
}

std::string bcdDuration(const Section& s, size_t i) {
    return std::format("{:02}:{:02}:{:02}", bcd(s.u8(i)), bcd(s.u8(i + 1)), bcd(s.u8(i + 2)));
}

// What the descriptors of one loop told us, for stream classification.
struct DescInfo {
    std::string language;
    int audioType = -1;
    std::string registration;
    bool ac3 = false, eac3 = false, dts = false, dvbSub = false, teletext = false;
    int subtitlingType = -1, teletextType = -1;
    std::string serviceName, serviceProvider;
    int serviceType = -1;
    std::string networkName;
};

const char* audioTypeName(int t) {
    switch (t) {
        case 0: return "undefined";
        case 1: return "clean effects";
        case 2: return "hearing impaired";
        case 3: return "visual impaired commentary";
        default: return "reserved";
    }
}

const char* descName(uint8_t tag) {
    switch (tag) {
        case 0x02: return "video_stream_descriptor";
        case 0x03: return "audio_stream_descriptor";
        case 0x05: return "registration_descriptor";
        case 0x06: return "data_stream_alignment_descriptor";
        case 0x09: return "CA_descriptor";
        case 0x0A: return "ISO_639_language_descriptor";
        case 0x0E: return "maximum_bitrate_descriptor";
        case 0x1C: return "MPEG-4_audio_descriptor";
        case 0x28: return "AVC_video_descriptor";
        case 0x2A: return "AVC_timing_and_HRD_descriptor";
        case 0x38: return "HEVC_video_descriptor";
        case 0x40: return "network_name_descriptor";
        case 0x41: return "service_list_descriptor";
        case 0x48: return "service_descriptor";
        case 0x4D: return "short_event_descriptor";
        case 0x4E: return "extended_event_descriptor";
        case 0x50: return "component_descriptor";
        case 0x52: return "stream_identifier_descriptor";
        case 0x54: return "content_descriptor";
        case 0x55: return "parental_rating_descriptor";
        case 0x56: return "teletext_descriptor";
        case 0x58: return "local_time_offset_descriptor";
        case 0x59: return "subtitling_descriptor";
        case 0x5F: return "private_data_specifier_descriptor";
        case 0x6A: return "AC-3_descriptor";
        case 0x7A: return "enhanced_AC-3_descriptor";
        case 0x7B: return "DTS_descriptor";
        case 0x7C: return "AAC_descriptor";
        case 0x7F: return "extension_descriptor";
        default: return "descriptor";
    }
}

class Decoder {
public:
    explicit Decoder(const Section& s) : s_(s) {}

    void f(Node& n, std::string name, FieldValue v, std::string disp, size_t i, size_t len) {
        n.field(std::move(name), std::move(v), std::move(disp), s_.range(i, len));
    }
    void u(Node& n, std::string name, uint64_t v, size_t i, size_t len, std::string disp = {}) {
        f(n, std::move(name), v, disp.empty() ? std::to_string(v) : std::move(disp), i, len);
    }
    void b(Node& n, std::string name, bool v, size_t i) { f(n, std::move(name), v, v ? "1" : "0", i, 1); }

    // Decodes a descriptor loop into child nodes of `parent`.
    void descriptors(Node& parent, size_t i, size_t len, DescInfo* info) {
        size_t end = std::min(i + len, s_.size());
        int guard = 0;
        while (i + 2 <= end && guard++ < 256) {
            uint8_t tag = s_.u8(i);
            size_t dl = s_.u8(i + 1);
            size_t body = i + 2;
            auto& n = parent.addChild("descriptor", descName(tag), s_.span(i, std::min(2 + dl, end - i)), 2);
            u(n, "descriptor_tag", tag, i, 1, hex(tag));
            u(n, "descriptor_length", dl, i + 1, 1);
            if (body + dl > end) {
                n.truncated = true;
                break;
            }
            one(n, tag, body, dl, info);
            i = body + dl;
        }
    }

private:
    const Section& s_;

    void one(Node& n, uint8_t tag, size_t p, size_t dl, DescInfo* info) {
        const Section& s = s_;
        switch (tag) {
            case 0x02:
                if (dl >= 1) {
                    uint8_t v = s.u8(p);
                    b(n, "multiple_frame_rate_flag", v & 0x80, p);
                    u(n, "frame_rate_code", (v >> 3) & 0x0F, p, 1);
                    b(n, "MPEG_1_only_flag", v & 0x04, p);
                    b(n, "constrained_parameter_flag", v & 0x02, p);
                    b(n, "still_picture_flag", v & 0x01, p);
                    if (!(v & 0x04) && dl >= 3) {
                        u(n, "profile_and_level_indication", s.u8(p + 1), p + 1, 1, hex(s.u8(p + 1)));
                        u(n, "chroma_format", s.u8(p + 2) >> 6, p + 2, 1);
                        b(n, "frame_rate_extension_flag", s.u8(p + 2) & 0x20, p + 2);
                    }
                }
                return;
            case 0x03:
                if (dl >= 1) {
                    uint8_t v = s.u8(p);
                    b(n, "free_format_flag", v & 0x80, p);
                    u(n, "ID", (v >> 6) & 1, p, 1);
                    u(n, "layer", (v >> 4) & 3, p, 1);
                    b(n, "variable_rate_audio_indicator", v & 0x08, p);
                }
                return;
            case 0x05:
                if (dl >= 4) {
                    std::string id = s.str(p, 4);
                    f(n, "format_identifier", id, id, p, 4);
                    if (info) info->registration = id;
                    if (dl > 4) {
                        std::span<const uint8_t> extra(s.d.data() + p + 4, dl - 4);
                        f(n, "additional_identification_info", hexString(extra), hexString(extra), p + 4, dl - 4);
                    }
                }
                return;
            case 0x06:
                if (dl >= 1) {
                    static const char* names[] = {"reserved", "slice or video access unit", "video access unit",
                                                  "GOP or SEQ", "SEQ"};
                    uint8_t t = s.u8(p);
                    u(n, "alignment_type", t, p, 1, std::format("{} ({})", t, t < 5 ? names[t] : "reserved"));
                }
                return;
            case 0x09:
                if (dl >= 4) {
                    u(n, "CA_system_ID", s.u16(p), p, 2, hex(s.u16(p), 4));
                    u(n, "CA_PID", s.u16(p + 2) & 0x1FFF, p + 2, 2, hex(s.u16(p + 2) & 0x1FFF, 4));
                }
                return;
            case 0x0A:
                for (size_t k = 0; k + 4 <= dl; k += 4) {
                    std::string l = lang3(s, p + k);
                    int at = s.u8(p + k + 3);
                    f(n, "ISO_639_language_code", l, l, p + k, 3);
                    u(n, "audio_type", static_cast<uint64_t>(at), p + k + 3, 1,
                      std::format("{} ({})", at, audioTypeName(at)));
                    if (info && k == 0) {
                        info->language = l;
                        info->audioType = at;
                    }
                }
                return;
            case 0x0E:
                if (dl >= 3) {
                    uint32_t r = s.u24(p) & 0x3FFFFF;
                    u(n, "maximum_bitrate", r, p, 3, std::format("{} x 50 bytes/s ({} bit/s)", r, uint64_t{r} * 400));
                }
                return;
            case 0x28:
                if (dl >= 4) {
                    u(n, "profile_idc", s.u8(p), p, 1);
                    u(n, "constraint_flags", s.u8(p + 1), p + 1, 1, hex(s.u8(p + 1)));
                    u(n, "level_idc", s.u8(p + 2), p + 2, 1);
                    uint8_t v = s.u8(p + 3);
                    b(n, "AVC_still_present", v & 0x80, p + 3);
                    b(n, "AVC_24_hour_picture_flag", v & 0x40, p + 3);
                    b(n, "frame_packing_SEI_not_present_flag", v & 0x20, p + 3);
                }
                return;
            case 0x38:
                if (dl >= 13) {
                    uint8_t v = s.u8(p);
                    u(n, "profile_space", v >> 6, p, 1);
                    b(n, "tier_flag", v & 0x20, p);
                    u(n, "profile_idc", v & 0x1F, p, 1);
                    u(n, "profile_compatibility_indication", s.u32(p + 1), p + 1, 4, hex(s.u32(p + 1), 8));
                    uint8_t c = s.u8(p + 5);
                    b(n, "progressive_source_flag", c & 0x80, p + 5);
                    b(n, "interlaced_source_flag", c & 0x40, p + 5);
                    b(n, "non_packed_constraint_flag", c & 0x20, p + 5);
                    b(n, "frame_only_constraint_flag", c & 0x10, p + 5);
                    u(n, "level_idc", s.u8(p + 11), p + 11, 1);
                    uint8_t g = s.u8(p + 12);
                    b(n, "temporal_layer_subset_flag", g & 0x80, p + 12);
                    b(n, "HEVC_still_present_flag", g & 0x40, p + 12);
                    b(n, "HEVC_24hr_picture_present_flag", g & 0x20, p + 12);
                    b(n, "sub_pic_hrd_params_not_present_flag", g & 0x10, p + 12);
                }
                return;
            case 0x40: {
                std::string nm = dvbText(s, p, dl);
                f(n, "network_name", nm, nm, p, dl);
                if (info) info->networkName = nm;
                return;
            }
            case 0x48:
                if (dl >= 2) {
                    uint8_t st = s.u8(p);
                    u(n, "service_type", st, p, 1, hex(st));
                    size_t pl = s.u8(p + 1);
                    std::string prov = dvbText(s, p + 2, pl);
                    f(n, "service_provider_name", prov, prov, p + 2, pl);
                    size_t nl = s.u8(p + 2 + pl);
                    std::string name = dvbText(s, p + 3 + pl, nl);
                    f(n, "service_name", name, name, p + 3 + pl, nl);
                    if (info) {
                        info->serviceType = st;
                        info->serviceProvider = prov;
                        info->serviceName = name;
                    }
                }
                return;
            case 0x4D:
                if (dl >= 5) {
                    std::string l = lang3(s, p);
                    f(n, "ISO_639_language_code", l, l, p, 3);
                    size_t nl = s.u8(p + 3);
                    std::string name = dvbText(s, p + 4, nl);
                    f(n, "event_name", name, name, p + 4, nl);
                    size_t tl = s.u8(p + 4 + nl);
                    std::string text = dvbText(s, p + 5 + nl, tl);
                    f(n, "text", text, text, p + 5 + nl, tl);
                }
                return;
            case 0x52:
                if (dl >= 1) u(n, "component_tag", s.u8(p), p, 1);
                return;
            case 0x56:
                for (size_t k = 0; k + 5 <= dl; k += 5) {
                    std::string l = lang3(s, p + k);
                    uint8_t t = s.u8(p + k + 3);
                    int type = t >> 3, mag = t & 7;
                    f(n, "ISO_639_language_code", l, l, p + k, 3);
                    static const char* tn[] = {"reserved", "initial page", "subtitle page", "additional information",
                                               "programme schedule", "hearing impaired subtitle page"};
                    u(n, "teletext_type", static_cast<uint64_t>(type), p + k + 3, 1,
                      std::format("{} ({})", type, type < 6 ? tn[type] : "reserved"));
                    u(n, "teletext_magazine_number", static_cast<uint64_t>(mag), p + k + 3, 1);
                    u(n, "teletext_page_number", s.u8(p + k + 4), p + k + 4, 1, hex(s.u8(p + k + 4)));
                    if (info && k == 0) {
                        info->teletext = true;
                        info->teletextType = type;
                        if (info->language.empty()) info->language = l;
                    }
                }
                if (info) info->teletext = true;
                return;
            case 0x58:
                for (size_t k = 0; k + 13 <= dl; k += 13) {
                    std::string c = lang3(s, p + k);
                    f(n, "country_code", c, c, p + k, 3);
                    uint8_t r = s.u8(p + k + 3);
                    u(n, "country_region_id", r >> 2, p + k + 3, 1);
                    bool neg = r & 1;
                    f(n, "local_time_offset", neg ? int64_t{-1} : int64_t{1},
                      std::format("{}{:02}:{:02}", neg ? "-" : "+", bcd(s.u8(p + k + 4)), bcd(s.u8(p + k + 5))),
                      p + k + 4, 2);
                    std::string tc = utcTime(s, p + k + 6);
                    f(n, "time_of_change", tc, tc, p + k + 6, 5);
                }
                return;
            case 0x59:
                for (size_t k = 0; k + 8 <= dl; k += 8) {
                    std::string l = lang3(s, p + k);
                    uint8_t t = s.u8(p + k + 3);
                    f(n, "ISO_639_language_code", l, l, p + k, 3);
                    std::string tn = (t >= 0x20 && t <= 0x25) ? "hard of hearing"
                                     : (t >= 0x10 && t <= 0x15) ? "normal"
                                                                : "other";
                    u(n, "subtitling_type", t, p + k + 3, 1, std::format("{} ({})", hex(t), tn));
                    u(n, "composition_page_id", s.u16(p + k + 4), p + k + 4, 2);
                    u(n, "ancillary_page_id", s.u16(p + k + 6), p + k + 6, 2);
                    if (info && k == 0) {
                        info->subtitlingType = t;
                        if (info->language.empty()) info->language = l;
                    }
                }
                if (info) info->dvbSub = true;
                return;
            case 0x6A:
            case 0x7A: {
                if (dl < 1) return;
                uint8_t fl = s.u8(p);
                bool e = tag == 0x7A;
                b(n, "component_type_flag", fl & 0x80, p);
                b(n, "bsid_flag", fl & 0x40, p);
                b(n, "mainid_flag", fl & 0x20, p);
                b(n, "asvc_flag", fl & 0x10, p);
                if (e) {
                    b(n, "mixinfoexists", fl & 0x08, p);
                    b(n, "substream1_flag", fl & 0x04, p);
                    b(n, "substream2_flag", fl & 0x02, p);
                    b(n, "substream3_flag", fl & 0x01, p);
                }
                size_t q = p + 1, end = p + dl;
                auto opt = [&](bool present, const char* name) {
                    if (present && q < end) {
                        u(n, name, s.u8(q), q, 1, hex(s.u8(q)));
                        ++q;
                    }
                };
                opt(fl & 0x80, "component_type");
                opt(fl & 0x40, "bsid");
                opt(fl & 0x20, "mainid");
                opt(fl & 0x10, "asvc");
                if (e) {
                    opt(fl & 0x04, "substream1");
                    opt(fl & 0x02, "substream2");
                    opt(fl & 0x01, "substream3");
                }
                if (info) (e ? info->eac3 : info->ac3) = true;
                return;
            }
            case 0x7B:
                if (dl >= 5) {
                    BitReader br(std::span<const uint8_t>(s.d.data() + p, 5));
                    uint64_t sr = br.bits(4), rate = br.bits(6), nblks = br.bits(7), fsize = br.bits(14),
                             sm = br.bits(6), lfe = br.bits(1), ext = br.bits(2);
                    u(n, "sample_rate_code", sr, p, 1);
                    u(n, "bit_rate_code", rate, p, 2);
                    u(n, "nblks", nblks, p + 1, 2);
                    u(n, "fsize", fsize, p + 2, 2);
                    u(n, "surround_mode", sm, p + 3, 2);
                    b(n, "lfe_flag", lfe != 0, p + 4);
                    u(n, "extended_surround_flag", ext, p + 4, 1);
                }
                if (info) info->dts = true;
                return;
            case 0x7F:
                if (dl >= 1) u(n, "descriptor_tag_extension", s.u8(p), p, 1, hex(s.u8(p)));
                return;
            default:
                if (dl > 0) {
                    std::span<const uint8_t> raw(s.d.data() + p, dl);
                    f(n, "data", hexString(raw), hexString(raw), p, dl);
                }
                return;
        }
    }
};

struct EsInfo {
    uint16_t program = 0;
    uint16_t pid = 0;
    uint8_t streamType = 0;
    DescInfo desc;
    Node* node = nullptr;
};

struct ProgramInfo {
    uint16_t number = 0;
    uint16_t pmtPid = 0;
    uint16_t pcrPid = kNullPid;
    bool pmtSeen = false;
    std::string serviceName, serviceProvider;
};

struct PesUnit {
    bool open = false;
    uint64_t off = 0, size = 0;
    int64_t pts = 0, dts = 0;
    bool key = false;
};

struct PidState {
    uint64_t count = 0;
    uint64_t firstPkt = 0, lastPkt = 0;
    int lastCc = -1;
    bool dup = false;
    uint64_t ccErrors = 0;
    std::vector<uint64_t> ccOffsets;
    struct Chunk { uint64_t start, last, n; };
    std::vector<Chunk> chunks;
    uint64_t tei = 0, scrambled = 0;
    // PCR, unwrapped on the 33-bit base.
    uint64_t pcrCount = 0;
    int64_t pcrPrevBase = 0, pcrBaseUnw = 0, pcrFirst = 0, pcrMax = 0;
    // PES timing, PTS unwrapped across the 33-bit wrap.
    uint64_t pesUnits = 0, pesNoPts = 0;
    std::vector<uint64_t> noPtsOffsets;
    uint8_t streamId = 0;
    bool havePts = false;
    int64_t prevPtsRaw = 0, ptsUnw = 0, ptsFirst = 0, ptsMax = 0;
    PesUnit pes;
    std::vector<Stream::Sample> samples;
    // PSI reassembly.
    Section sec;
    bool secActive = false;
};

struct TableKey {
    uint16_t pid;
    uint8_t tableId;
    uint32_t ext;
    uint8_t version, section;
    auto operator<=>(const TableKey&) const = default;
};

class Scan {
public:
    Scan(const ByteSource& src, Analysis& out, const Options& opt, Layout L)
        : src_(src), out_(out), opt_(opt), L_(L), pids_(8192) {
        psi_.fill(false);
        for (int p : {0x0000, 0x0010, 0x0011, 0x0012, 0x0014}) psi_[p] = true;
    }

    void run();

private:
    const ByteSource& src_;
    Analysis& out_;
    const Options& opt_;
    Layout L_;
    std::vector<std::unique_ptr<PidState>> pids_;
    std::array<bool, 8192> psi_{};
    std::vector<std::unique_ptr<Node>> tables_;
    std::map<TableKey, Node*> seen_;
    std::map<std::pair<uint16_t, uint8_t>, Node*> timeTables_;
    Node* eit_ = nullptr;
    uint64_t eitSections_ = 0, eitDecoded_ = 0;
    std::set<uint8_t> eitTableIds_;
    std::map<uint16_t, ProgramInfo> programs_;
    std::vector<EsInfo> es_;
    std::set<std::pair<uint16_t, uint16_t>> esSeen_;
    std::set<uint16_t> esPids_;
    bool patSeen_ = false;
    uint64_t crcFails_ = 0;
    std::vector<uint64_t> crcOffsets_;
    std::set<uint16_t> crcPids_;
    uint64_t lostSync_ = 0, lostBytes_ = 0;
    std::vector<uint64_t> lostOffsets_;
    uint64_t packets_ = 0;
    uint64_t truncAt_ = UINT64_MAX;

    PidState& st(uint16_t pid) {
        auto& p = pids_[pid];
        if (!p) p = std::make_unique<PidState>();
        return *p;
    }

    void packet(uint64_t pos);
    void psiPayload(PidState& s, uint16_t pid, bool pusi, uint64_t off, std::span<const uint8_t> pl);
    void feed(PidState& s, std::span<const uint8_t> d, uint64_t fileOff);
    void drain(PidState& s, uint16_t pid);
    void section(Section& sec);
    void pesStart(PidState& s, uint64_t off, std::span<const uint8_t> pl, bool rai);
    void pesFinish(PidState& s);
    void finish();
    void buildStreams(Node& root);
    void buildGroups(Node& root);
    std::string pidRole(uint16_t pid) const;
};

void Scan::run() {
    const uint64_t size = src_.size();
    uint64_t pos = L_.firstSync;
    if (L_.firstSync > L_.prefix) {
        // Leading bytes before the first packet: count them as lost sync so
        // the damage is visible rather than silently skipped.
        ++lostSync_;
        lostBytes_ += L_.firstSync - L_.prefix;
        lostOffsets_.push_back(0);
    }
    uint64_t guard = 2 * (size / 188) + 16;
    while (guard-- > 0) {
        uint64_t start = pos - L_.prefix;
        if (start >= size) break;
        if (size - start < L_.stride) {
            truncAt_ = start;
            break;
        }
        if (byteAt(src_, pos) != 0x47) {
            uint64_t next = resync(src_, pos + 1, L_);
            ++lostSync_;
            lostBytes_ += next - pos;
            if (lostOffsets_.size() < kMaxOffsets) lostOffsets_.push_back(start);
            if (next >= size) {
                break;
            }
            pos = next;
            continue;
        }
        packet(pos);
        pos += L_.stride;
    }
    finish();
}

void Scan::packet(uint64_t pos) {
    auto b = src_.view(pos, 188);
    if (b.size() < 188) return;
    const uint64_t start = pos - L_.prefix;
    ++packets_;
    bool tei = b[1] & 0x80, pusi = b[1] & 0x40;
    uint16_t pid = static_cast<uint16_t>(((b[1] & 0x1F) << 8) | b[2]);
    uint8_t sc = b[3] >> 6, afc = (b[3] >> 4) & 3, cc = b[3] & 0x0F;
    PidState& s = st(pid);
    if (s.count == 0) s.firstPkt = start;
    s.lastPkt = start;
    if (s.count % kChunk == 0) s.chunks.push_back({start, start, 0});
    s.chunks.back().last = start;
    ++s.chunks.back().n;
    ++s.count;
    if (tei) ++s.tei;
    if (sc) ++s.scrambled;

    size_t idx = 4;
    bool disc = false, rai = false;
    if (afc & 2) {
        size_t afl = b[4];
        idx = 5 + afl;
        if (afl > 0) {
            uint8_t fl = b[5];
            disc = fl & 0x80;
            rai = fl & 0x40;
            if ((fl & 0x10) && afl >= 7) {
                int64_t base = (int64_t{b[6]} << 25) | (int64_t{b[7]} << 17) | (int64_t{b[8]} << 9) |
                               (int64_t{b[9]} << 1) | (b[10] >> 7);
                int64_t ext = ((b[10] & 1) << 8) | b[11];
                if (s.pcrCount == 0) s.pcrBaseUnw = base;
                else s.pcrBaseUnw += wrapDelta(base, s.pcrPrevBase);
                s.pcrPrevBase = base;
                int64_t v = s.pcrBaseUnw * 300 + ext;
                if (s.pcrCount == 0) s.pcrFirst = s.pcrMax = v;
                s.pcrMax = std::max(s.pcrMax, v);
                ++s.pcrCount;
            }
        }
    }
    bool hasPayload = (afc & 1) && idx < 188;

    bool ccBad = false;
    if (pid != kNullPid && afc != 0) {
        if (s.lastCc >= 0 && !disc) {
            if (afc & 1) {
                if (cc == s.lastCc) {
                    ccBad = s.dup;  // one duplicate is legal, two are not
                    s.dup = true;
                } else {
                    ccBad = cc != ((s.lastCc + 1) & 0x0F);
                    s.dup = false;
                }
            } else {
                ccBad = cc != s.lastCc;
            }
        }
        if (ccBad) {
            ++s.ccErrors;
            if (s.ccOffsets.size() < kMaxOffsets) s.ccOffsets.push_back(start);
        }
        s.lastCc = cc;
    }

    if (!hasPayload) return;
    std::span<const uint8_t> pl = b.subspan(idx);
    uint64_t plOff = pos + idx;
    if (psi_[pid]) {
        if (ccBad) s.secActive = false;
        psiPayload(s, pid, pusi, plOff, pl);
    } else if (pid != kNullPid) {
        if (pusi && pl.size() >= 3 && pl[0] == 0 && pl[1] == 0 && pl[2] == 1) {
            pesStart(s, plOff, pl, rai);
        } else if (s.pes.open) {
            s.pes.size += pl.size();
        }
    }
}

void Scan::pesFinish(PidState& s) {
    if (!s.pes.open) return;
    s.pes.open = false;
    if (opt_.frameIndex) s.samples.push_back({s.pes.off, s.pes.size, s.pes.dts, s.pes.pts, s.pes.key});
}

void Scan::pesStart(PidState& s, uint64_t off, std::span<const uint8_t> pl, bool rai) {
    pesFinish(s);
    ++s.pesUnits;
    uint8_t sid = pl.size() > 3 ? pl[3] : 0;
    s.streamId = sid;
    s.pes = {true, off, pl.size(), 0, 0, rai};
    bool hasOptional = !(sid == 0xBC || sid == 0xBE || sid == 0xBF || sid == 0xF0 || sid == 0xF1 || sid == 0xFF ||
                         sid == 0xF2 || sid == 0xF8);
    bool gotPts = false;
    if (hasOptional && pl.size() >= 9 && (pl[6] & 0xC0) == 0x80) {
        uint8_t flags = pl[7] >> 6;
        auto ts = [&](size_t i) {
            return (int64_t{(pl[i] >> 1) & 7} << 30) | (int64_t{pl[i + 1]} << 22) | (int64_t{pl[i + 2] >> 1} << 15) |
                   (int64_t{pl[i + 3]} << 7) | (pl[i + 4] >> 1);
        };
        if ((flags & 2) && pl.size() >= 14) {
            int64_t pts = ts(9);
            int64_t dts = (flags == 3 && pl.size() >= 19) ? ts(14) : pts;
            if (!s.havePts) {
                s.ptsUnw = s.ptsFirst = s.ptsMax = pts;
                s.havePts = true;
            } else {
                s.ptsUnw += wrapDelta(pts, s.prevPtsRaw);
            }
            s.prevPtsRaw = pts;
            s.ptsMax = std::max(s.ptsMax, s.ptsUnw);
            s.pes.pts = s.ptsUnw;
            s.pes.dts = s.ptsUnw - wrapDelta(pts, dts);
            gotPts = true;
        }
    }
    // Only audio, video and private stream 1 are expected to carry PTS.
    bool timed = sid == 0xBD || (sid >= 0xC0 && sid <= 0xEF) || sid == 0xFD;
    if (!gotPts && timed) {
        ++s.pesNoPts;
        if (s.noPtsOffsets.size() < kMaxOffsets) s.noPtsOffsets.push_back(off);
        s.pes.pts = s.pes.dts = s.havePts ? s.ptsUnw : 0;
    }
}

void Scan::psiPayload(PidState& s, uint16_t pid, bool pusi, uint64_t off, std::span<const uint8_t> pl) {
    if (pusi) {
        size_t ptr = pl[0];
        if (1 + ptr > pl.size()) {
            s.secActive = false;
            return;
        }
        if (s.secActive && ptr > 0) {
            feed(s, pl.subspan(1, ptr), off + 1);
            drain(s, pid);
        }
        s.sec = Section{};
        s.sec.pid = pid;
        s.secActive = true;
        feed(s, pl.subspan(1 + ptr), off + 1 + ptr);
        drain(s, pid);
    } else if (s.secActive) {
        feed(s, pl, off);
        drain(s, pid);
    }
}

void Scan::feed(PidState& s, std::span<const uint8_t> d, uint64_t fileOff) {
    if (d.empty()) return;
    s.sec.segs.push_back({s.sec.d.size(), fileOff, d.size()});
    s.sec.d.insert(s.sec.d.end(), d.begin(), d.end());
}

void Scan::drain(PidState& s, uint16_t pid) {
    int guard = 0;
    while (s.secActive && guard++ < 64) {
        Section& b = s.sec;
        if (b.d.empty()) return;
        if (b.d[0] == 0xFF) {  // stuffing to the end of the packet
            s.secActive = false;
            return;
        }
        if (b.d.size() < 3) return;
        size_t len = 3 + (b.u16(1) & 0x0FFF);
        if (len > 4096 + 3) {
            s.secActive = false;
            return;
        }
        if (b.d.size() < len) return;
        Section one;
        one.pid = pid;
        one.d.assign(b.d.begin(), b.d.begin() + static_cast<std::ptrdiff_t>(len));
        for (const auto& g : b.segs)
            if (g.at < len) one.segs.push_back({g.at, g.file, std::min(g.len, len - g.at)});
        // Rebase what is left, which is the start of the next section.
        Section rest;
        rest.pid = pid;
        rest.d.assign(b.d.begin() + static_cast<std::ptrdiff_t>(len), b.d.end());
        for (const auto& g : b.segs) {
            if (g.at + g.len <= len) continue;
            uint64_t cut = g.at < len ? len - g.at : 0;
            rest.segs.push_back({g.at + cut - len, g.file + cut, g.len - cut});
        }
        s.sec = std::move(rest);
        section(one);
    }
}

const char* tableName(uint8_t t) {
    if (t == 0x00) return "PAT";
    if (t == 0x01) return "CAT";
    if (t == 0x02) return "PMT";
    if (t == 0x40 || t == 0x41) return "NIT";
    if (t == 0x42 || t == 0x46) return "SDT";
    if (t == 0x4A) return "BAT";
    if (t >= 0x4E && t <= 0x6F) return "EIT";
    if (t == 0x70) return "TDT";
    if (t == 0x73) return "TOT";
    if (t == 0xFC) return "SCTE-35";
    return "section";
}

void Scan::section(Section& sec) {
    const uint8_t tid = sec.u8(0);
    const bool syntax = sec.u8(1) & 0x80;
    const size_t len = sec.size();
    const uint16_t pid = sec.pid;
    if (tid == 0xFF) return;

    bool hasCrc = syntax || tid == 0x73;
    bool crcOk = true;
    uint32_t stored = 0, computed = 0;
    if (hasCrc) {
        if (len < (syntax ? 12u : 7u)) return;
        stored = sec.u32(len - 4);
        computed = crc32mpeg(sec.d.data(), len - 4);
        crcOk = stored == computed;
        if (!crcOk) {
            ++crcFails_;
            crcPids_.insert(pid);
            if (crcOffsets_.size() < kMaxOffsets) crcOffsets_.push_back(sec.fileOf(0));
            return;  // a damaged table must not define streams
        }
    }

    const bool isEit = tid >= 0x4E && tid <= 0x6F;
    const uint32_t ext = syntax ? sec.u16(3) : 0;
    const uint8_t version = syntax ? (sec.u8(5) >> 1) & 0x1F : 0;
    const uint8_t secNo = syntax ? sec.u8(6) : 0;

    Node* parent = nullptr;
    if (tid == 0x70 || tid == 0x73) {
        auto it = timeTables_.find({pid, tid});
        if (it != timeTables_.end()) {
            Node* n = it->second;
            for (auto& f : n->fields)
                if (f.name == "occurrences") {
                    auto v = std::get<uint64_t>(f.value) + 1;
                    f.value = v;
                    f.display = std::to_string(v);
                }
            return;
        }
    } else {
        TableKey key{pid, tid, ext, version, secNo};
        auto it = seen_.find(key);
        if (it != seen_.end()) {
            Node* n = it->second;
            if (n)
                for (auto& f : n->fields)
                    if (f.name == "occurrences") {
                        auto v = std::get<uint64_t>(f.value) + 1;
                        f.value = v;
                        f.display = std::to_string(v);
                    }
            if (isEit) ++eitSections_;
            return;
        }
        if (isEit) {
            ++eitSections_;
            eitTableIds_.insert(tid);
            if (!eit_) {
                auto e = std::make_unique<Node>();
                e->kind = "table";
                e->name = "EIT";
                e->label = "Event Information Table (summary)";
                e->range = sec.span(0, len);
                eit_ = e.get();
                tables_.push_back(std::move(e));
            }
            if (eitDecoded_ >= kMaxEitNodes) {
                seen_[key] = nullptr;
                return;
            }
            ++eitDecoded_;
            parent = eit_;
        }
        if (tid == 0x00) patSeen_ = true;
    }

    auto node = std::make_unique<Node>();
    Node& n = *node;
    n.kind = "table";
    n.name = tableName(tid);
    n.range = sec.span(0, len);
    n.headerSize = syntax ? 8 : 3;
    Decoder d(sec);
    d.u(n, "table_id", tid, 0, 1, hex(tid));
    d.b(n, "section_syntax_indicator", syntax, 1);
    d.u(n, "section_length", len - 3, 1, 2);
    n.field("PID", uint64_t{pid}, hex(pid, 4));
    const char* extName = "table_id_extension";
    switch (tid) {
        case 0x00: extName = "transport_stream_id"; break;
        case 0x02: extName = "program_number"; break;
        case 0x40: case 0x41: extName = "network_id"; break;
        case 0x42: case 0x46: extName = "transport_stream_id"; break;
        default: if (isEit) extName = "service_id"; break;
    }
    if (syntax) {
        d.u(n, extName, ext, 3, 2);
        d.u(n, "version_number", version, 5, 1);
        d.b(n, "current_next_indicator", sec.u8(5) & 1, 5);
        d.u(n, "section_number", secNo, 6, 1);
        d.u(n, "last_section_number", sec.u8(7), 7, 1);
    }
    const size_t bodyEnd = hasCrc ? len - 4 : len;

    switch (tid) {
        case 0x00: {
            n.label = "Program Association Table";
            for (size_t i = 8; i + 4 <= bodyEnd; i += 4) {
                uint16_t prog = static_cast<uint16_t>(sec.u16(i));
                uint16_t p = static_cast<uint16_t>(sec.u16(i + 2) & 0x1FFF);
                auto& e = n.addChild("entry", prog == 0 ? "network" : std::format("program {}", prog),
                                     sec.span(i, 4));
                d.u(e, "program_number", prog, i, 2);
                d.u(e, prog == 0 ? "network_PID" : "program_map_PID", p, i + 2, 2, hex(p, 4));
                psi_[p] = true;
                if (prog != 0 && !programs_.contains(prog)) programs_[prog] = {prog, p, kNullPid, false, {}, {}};
            }
            break;
        }
        case 0x02: {
            uint16_t prog = static_cast<uint16_t>(ext);
            n.label = std::format("Program Map Table (program {})", prog);
            uint16_t pcr = static_cast<uint16_t>(sec.u16(8) & 0x1FFF);
            d.u(n, "PCR_PID", pcr, 8, 2, hex(pcr, 4));
            size_t pil = sec.u16(10) & 0x0FFF;
            d.u(n, "program_info_length", pil, 10, 2);
            d.descriptors(n, 12, pil, nullptr);
            auto& pi = programs_[prog];
            pi.number = prog;
            if (pi.pmtPid == 0) pi.pmtPid = pid;
            pi.pcrPid = pcr;
            pi.pmtSeen = true;
            size_t i = 12 + pil;
            int guard = 0;
            while (i + 5 <= bodyEnd && guard++ < 512) {
                uint8_t stype = sec.u8(i);
                uint16_t ep = static_cast<uint16_t>(sec.u16(i + 1) & 0x1FFF);
                size_t eil = sec.u16(i + 3) & 0x0FFF;
                auto& e = n.addChild("entry", std::format("PID {}", hex(ep, 4)),
                                     sec.span(i, std::min(5 + eil, bodyEnd - i)), 5);
                d.u(e, "stream_type", stype, i, 1, hex(stype));
                d.u(e, "elementary_PID", ep, i + 1, 2, hex(ep, 4));
                d.u(e, "ES_info_length", eil, i + 3, 2);
                EsInfo info{prog, ep, stype, {}, &e};
                d.descriptors(e, i + 5, std::min(eil, bodyEnd - (i + 5)), &info.desc);
                if (i + 5 + eil > bodyEnd) e.truncated = true;
                if (esSeen_.insert({prog, ep}).second) {
                    es_.push_back(std::move(info));
                    esPids_.insert(ep);
                }
                i += 5 + eil;
            }
            break;
        }
        case 0x40:
        case 0x41: {
            n.label = tid == 0x40 ? "Network Information Table (actual)" : "Network Information Table (other)";
            size_t ndl = sec.u16(8) & 0x0FFF;
            d.u(n, "network_descriptors_length", ndl, 8, 2);
            d.descriptors(n, 10, ndl, nullptr);
            size_t i = 10 + ndl;
            size_t tll = sec.u16(i) & 0x0FFF;
            d.u(n, "transport_stream_loop_length", tll, i, 2);
            i += 2;
            size_t end = std::min(i + tll, bodyEnd);
            int guard = 0;
            while (i + 6 <= end && guard++ < 256) {
                size_t tdl = sec.u16(i + 4) & 0x0FFF;
                auto& e = n.addChild("entry", std::format("transport_stream {}", sec.u16(i)),
                                     sec.span(i, std::min(6 + tdl, end - i)), 6);
                d.u(e, "transport_stream_id", sec.u16(i), i, 2);
                d.u(e, "original_network_id", sec.u16(i + 2), i + 2, 2);
                d.u(e, "transport_descriptors_length", tdl, i + 4, 2);
                d.descriptors(e, i + 6, std::min(tdl, end - (i + 6)), nullptr);
                i += 6 + tdl;
            }
            break;
        }
        case 0x42:
        case 0x46: {
            n.label = tid == 0x42 ? "Service Description Table (actual)" : "Service Description Table (other)";
            d.u(n, "original_network_id", sec.u16(8), 8, 2);
            size_t i = 11;
            int guard = 0;
            while (i + 5 <= bodyEnd && guard++ < 512) {
                uint16_t sid = static_cast<uint16_t>(sec.u16(i));
                size_t dll = sec.u16(i + 3) & 0x0FFF;
                auto& e = n.addChild("entry", std::format("service {}", sid),
                                     sec.span(i, std::min(5 + dll, bodyEnd - i)), 5);
                d.u(e, "service_id", sid, i, 2);
                d.b(e, "EIT_schedule_flag", sec.u8(i + 2) & 2, i + 2);
                d.b(e, "EIT_present_following_flag", sec.u8(i + 2) & 1, i + 2);
                static const char* rs[] = {"undefined", "not running", "starts soon", "pausing", "running",
                                           "off-air", "reserved", "reserved"};
                uint8_t run = sec.u8(i + 3) >> 5;
                d.u(e, "running_status", run, i + 3, 1, std::format("{} ({})", run, rs[run & 7]));
                d.b(e, "free_CA_mode", sec.u8(i + 3) & 0x10, i + 3);
                d.u(e, "descriptors_loop_length", dll, i + 3, 2);
                DescInfo di;
                d.descriptors(e, i + 5, std::min(dll, bodyEnd - (i + 5)), &di);
                if (tid == 0x42 && !di.serviceName.empty()) {
                    auto it = programs_.find(sid);
                    if (it != programs_.end()) {
                        it->second.serviceName = di.serviceName;
                        it->second.serviceProvider = di.serviceProvider;
                    }
                    e.label = di.serviceName;
                }
                i += 5 + dll;
            }
            break;
        }
        case 0x70:
        case 0x73: {
            n.label = tid == 0x70 ? "Time and Date Table" : "Time Offset Table";
            std::string t = utcTime(sec, 3);
            d.f(n, "UTC_time", t, t, 3, 5);
            if (tid == 0x73) {
                size_t dll = sec.u16(8) & 0x0FFF;
                d.u(n, "descriptors_loop_length", dll, 8, 2);
                d.descriptors(n, 10, std::min(dll, bodyEnd > 10 ? bodyEnd - 10 : 0), nullptr);
            }
            break;
        }
        default:
            if (isEit) {
                n.label = std::format("EIT table 0x{:02X}, service {}", tid, ext);
                d.u(n, "transport_stream_id", sec.u16(8), 8, 2);
                d.u(n, "original_network_id", sec.u16(10), 10, 2);
                d.u(n, "segment_last_section_number", sec.u8(12), 12, 1);
                d.u(n, "last_table_id", sec.u8(13), 13, 1, hex(sec.u8(13)));
                size_t i = 14;
                int guard = 0;
                while (i + 12 <= bodyEnd && guard++ < 256) {
                    size_t dll = sec.u16(i + 10) & 0x0FFF;
                    auto& e = n.addChild("entry", std::format("event {}", sec.u16(i)),
                                         sec.span(i, std::min(12 + dll, bodyEnd - i)), 12);
                    d.u(e, "event_id", sec.u16(i), i, 2);
                    std::string t = utcTime(sec, i + 2);
                    d.f(e, "start_time", t, t, i + 2, 5);
                    std::string du = bcdDuration(sec, i + 7);
                    d.f(e, "duration", du, du, i + 7, 3);
                    d.u(e, "running_status", sec.u8(i + 10) >> 5, i + 10, 1);
                    d.u(e, "descriptors_loop_length", dll, i + 10, 2);
                    d.descriptors(e, i + 12, std::min(dll, bodyEnd - (i + 12)), nullptr);
                    i += 12 + dll;
                }
            } else {
                n.label = std::format("table 0x{:02X}", tid);
            }
            break;
    }
    if (hasCrc) {
        d.u(n, "CRC_32", stored, len - 4, 4, std::format("{} (ok)", hex(stored, 8)));
        (void)computed;
    }
    n.field("occurrences", uint64_t{1}, "1");

    Node* raw = node.get();
    if (parent) {
        parent->add(std::move(node));
        ByteRange& r = parent->range;
        uint64_t e = std::max(r.end(), raw->range.end());
        r.offset = std::min(r.offset, raw->range.offset);
        r.size = e - r.offset;
    } else {
        tables_.push_back(std::move(node));
    }
    if (tid == 0x70 || tid == 0x73) timeTables_[{pid, tid}] = raw;
    else seen_[TableKey{pid, tid, ext, version, secNo}] = raw;
}

std::pair<StreamKind, std::string> classify(const EsInfo& e, bool bluray) {
    using K = StreamKind;
    const auto& d = e.desc;
    const std::string& reg = d.registration;
    switch (e.streamType) {
        case 0x01: return {K::Video, "mpeg1video"};
        case 0x02: return {K::Video, "mpeg2video"};
        case 0x03: case 0x04: return {K::Audio, "mp2"};
        case 0x0F: return {K::Audio, "aac"};
        case 0x10: return {K::Video, "mpeg4"};
        case 0x11: return {K::Audio, "aac_latm"};
        case 0x15: return {K::Metadata, reg == "ID3 " ? "timed_id3" : "metadata"};
        case 0x1B: return {K::Video, "h264"};
        case 0x1C: return {K::Audio, "aac"};
        case 0x20: return {K::Video, "h264"};
        case 0x24: return {K::Video, "hevc"};
        case 0x25: return {K::Video, "hevc"};
        case 0x33: return {K::Video, "vvc"};
        case 0x42: return {K::Video, "cavs"};
        case 0x80: return {K::Audio, "pcm_bluray"};
        case 0x81: return {K::Audio, "ac3"};
        case 0x82: case 0x85: return {K::Audio, "dts"};
        case 0x86: return bluray ? std::pair{K::Audio, std::string("dts")} : std::pair{K::Data, std::string("scte_35")};
        case 0x83: return {K::Audio, "truehd"};
        case 0x84: case 0x87: case 0xA1: return {K::Audio, "eac3"};
        case 0x90: return {K::Subtitle, "hdmv_pgs_subtitle"};
        case 0x92: return {K::Subtitle, "hdmv_text_subtitle"};
        case 0xD1: return {K::Video, "dirac"};
        case 0xEA: return {K::Video, "vc1"};
        default: break;
    }
    if (e.streamType == 0x06 || e.streamType == 0x05 || e.streamType >= 0x80) {
        if (d.eac3 || reg == "EAC3") return {K::Audio, "eac3"};
        if (d.ac3 || reg == "AC-3") return {K::Audio, "ac3"};
        if (d.dts || reg == "DTS1" || reg == "DTS2" || reg == "DTS3") return {K::Audio, "dts"};
        if (reg == "Opus") return {K::Audio, "opus"};
        if (reg == "HEVC") return {K::Video, "hevc"};
        if (reg == "BSSD") return {K::Audio, "s302m"};
        if (d.dvbSub) return {K::Subtitle, "dvb_subtitle"};
        if (d.teletext) return {K::Subtitle, "dvb_teletext"};
        if (reg == "KLVA") return {K::Data, "klv"};
        if (reg == "ID3 ") return {K::Metadata, "timed_id3"};
    }
    return {K::Unknown, "unknown"};
}

std::string Scan::pidRole(uint16_t pid) const {
    if (pid == 0) return "PAT";
    if (pid == kNullPid) return "null";
    if (pid == 0x10) return "NIT";
    if (pid == 0x11) return "SDT";
    if (pid == 0x12) return "EIT";
    if (pid == 0x14) return "TDT/TOT";
    for (const auto& [num, p] : programs_)
        if (p.pmtPid == pid) return std::format("PMT, program {}", num);
    for (const auto& e : es_)
        if (e.pid == pid) return toString(classify(e, L_.stride == 192).first);
    for (const auto& [num, p] : programs_)
        if (p.pcrPid == pid) return "PCR";
    return "unreferenced";
}

void Scan::buildStreams(Node&) {
    for (const auto& e : es_) {
        Stream s;
        s.id = e.pid;
        auto [kind, codec] = classify(e, L_.stride == 192);
        s.kind = kind;
        s.codec = codec;
        s.codecTag = hex(e.streamType);
        s.language = e.desc.language;
        s.node = e.node;
        s.timescale = 90000;
        if (e.desc.audioType == 2) s.hearingImpaired = true;
        if (e.desc.audioType == 3) {
            s.visualImpaired = true;
            s.tags["audio_type"] = "visual impaired commentary";
        }
        if (e.desc.subtitlingType >= 0x20 && e.desc.subtitlingType <= 0x25) s.hearingImpaired = true;
        if (e.desc.teletextType == 5) s.hearingImpaired = true;
        if (!e.desc.registration.empty()) s.tags["registration"] = e.desc.registration;
        s.refs.push_back({"program", -1, std::to_string(e.program)});
        auto pit = programs_.find(e.program);
        if (pit != programs_.end()) {
            if (!pit->second.serviceName.empty()) s.tags["service_name"] = pit->second.serviceName;
            if (!pit->second.serviceProvider.empty()) s.tags["service_provider"] = pit->second.serviceProvider;
        }
        if (const auto& ps = pids_[e.pid]) {
            if (ps->havePts) {
                s.startSec = static_cast<double>(ps->ptsFirst) / 90000.0;
                s.durationSec = static_cast<double>(ps->ptsMax - ps->ptsFirst) / 90000.0;
            }
            if (ps->pesUnits) s.sampleCount = ps->pesUnits;
            s.samples = ps->samples;
        }
        out_.streams.push_back(std::move(s));
    }
}

std::unique_ptr<Node> packetNode(const ByteSource& src, const Layout& L, uint64_t start, uint64_t number,
                                 bool psi) {
    auto n = std::make_unique<Node>();
    n->kind = "packet";
    n->name = "packet";
    n->label = std::format("#{} @ 0x{:X}", number, start);
    n->range = {start, L.stride};
    const uint64_t pos = start + L.prefix;
    auto b = src.view(pos, 188);
    if (b.size() < 188) {
        n->truncated = true;
        return n;
    }
    if (L.prefix == 4) {
        auto p = src.view(start, 4);
        if (p.size() == 4) {
            uint32_t v = (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
            n->field("copy_permission_indicator", uint64_t{v >> 30}, std::to_string(v >> 30), ByteRange{start, 1});
            uint32_t ats = v & 0x3FFFFFFF;
            n->field("arrival_time_stamp", uint64_t{ats}, std::format("{} ({:.6f} s at 27 MHz)", ats, ats / 27e6),
                     ByteRange{start, 4});
        }
    }
    auto f = [&](Node& t, const char* name, uint64_t v, uint64_t off, uint64_t len, std::string disp = {}) {
        t.field(name, v, disp.empty() ? std::to_string(v) : std::move(disp), ByteRange{off, len});
    };
    bool pusi = b[1] & 0x40;
    uint16_t pid = static_cast<uint16_t>(((b[1] & 0x1F) << 8) | b[2]);
    uint8_t afc = (b[3] >> 4) & 3;
    f(*n, "sync_byte", b[0], pos, 1, hex(b[0]));
    f(*n, "transport_error_indicator", b[1] >> 7, pos + 1, 1);
    f(*n, "payload_unit_start_indicator", pusi, pos + 1, 1);
    f(*n, "transport_priority", (b[1] >> 5) & 1, pos + 1, 1);
    f(*n, "PID", pid, pos + 1, 2, hex(pid, 4));
    f(*n, "transport_scrambling_control", b[3] >> 6, pos + 3, 1);
    static const char* afcNames[] = {"reserved", "payload only", "adaptation field only", "adaptation field and payload"};
    f(*n, "adaptation_field_control", afc, pos + 3, 1, std::format("{} ({})", afc, afcNames[afc]));
    f(*n, "continuity_counter", b[3] & 0x0F, pos + 3, 1);
    size_t idx = 4;
    if (afc & 2) {
        size_t afl = b[4];
        auto& a = n->addChild("adaptation_field", "adaptation_field", {pos + 4, std::min<uint64_t>(1 + afl, 184)}, 1);
        f(a, "adaptation_field_length", afl, pos + 4, 1);
        if (5 + afl > 188) a.truncated = true;
        if (afl > 0) {
            uint8_t fl = b[5];
            static const char* names[] = {"discontinuity_indicator", "random_access_indicator",
                                          "elementary_stream_priority_indicator", "PCR_flag", "OPCR_flag",
                                          "splicing_point_flag", "transport_private_data_flag",
                                          "adaptation_field_extension_flag"};
            for (int k = 0; k < 8; ++k) f(a, names[k], (fl >> (7 - k)) & 1, pos + 5, 1);
            size_t q = 6;
            auto clock = [&](const char* name) {
                if (q + 6 > 5 + afl || q + 6 > 188) return;
                uint64_t base = (uint64_t{b[q]} << 25) | (uint64_t{b[q + 1]} << 17) | (uint64_t{b[q + 2]} << 9) |
                                (uint64_t{b[q + 3]} << 1) | (b[q + 4] >> 7);
                uint64_t ext = ((b[q + 4] & 1u) << 8) | b[q + 5];
                uint64_t v = base * 300 + ext;
                f(a, name, v, pos + q, 6, std::format("{} ({:.6f} s)", v, v / 27e6));
                q += 6;
            };
            if (fl & 0x10) clock("PCR");
            if (fl & 0x08) clock("OPCR");
            if ((fl & 0x04) && q < 5 + afl && q < 188) {
                f(a, "splice_countdown", b[q], pos + q, 1, std::to_string(static_cast<int8_t>(b[q])));
            }
        }
        idx = 5 + afl;
    }
    n->headerSize = L.prefix + std::min<uint64_t>(idx, 188);
    if ((afc & 1) && idx < 188) {
        uint64_t plOff = pos + idx;
        auto pl = b.subspan(idx);
        if (psi && pusi) {
            f(*n, "pointer_field", pl[0], plOff, 1);
        } else if (pusi && pl.size() >= 9 && pl[0] == 0 && pl[1] == 0 && pl[2] == 1) {
            uint8_t sid = pl[3];
            size_t hl = pl[8];
            auto& h = n->addChild("header", "PES", {plOff, std::min<uint64_t>(9 + hl, pl.size())}, 6);
            f(h, "packet_start_code_prefix", 1, plOff, 3, "0x000001");
            std::string sn = sid == 0xBD ? "private_stream_1"
                             : sid == 0xBF ? "private_stream_2"
                             : sid == 0xBE ? "padding_stream"
                             : (sid >= 0xC0 && sid <= 0xDF) ? "audio"
                             : (sid >= 0xE0 && sid <= 0xEF) ? "video"
                             : sid == 0xFC ? "metadata"
                             : sid == 0xFD ? "extended_stream_id"
                                           : "other";
            f(h, "stream_id", sid, plOff + 3, 1, std::format("{} ({})", hex(sid), sn));
            uint64_t plen = (uint64_t{pl[4]} << 8) | pl[5];
            f(h, "PES_packet_length", plen, plOff + 4, 2, plen ? std::to_string(plen) : "0 (unbounded)");
            if ((pl[6] & 0xC0) == 0x80) {
                f(h, "PES_scrambling_control", (pl[6] >> 4) & 3, plOff + 6, 1);
                f(h, "PES_priority", (pl[6] >> 3) & 1, plOff + 6, 1);
                f(h, "data_alignment_indicator", (pl[6] >> 2) & 1, plOff + 6, 1);
                f(h, "copyright", (pl[6] >> 1) & 1, plOff + 6, 1);
                f(h, "original_or_copy", pl[6] & 1, plOff + 6, 1);
                uint8_t ptsdts = pl[7] >> 6;
                f(h, "PTS_DTS_flags", ptsdts, plOff + 7, 1);
                f(h, "ESCR_flag", (pl[7] >> 5) & 1, plOff + 7, 1);
                f(h, "ES_rate_flag", (pl[7] >> 4) & 1, plOff + 7, 1);
                f(h, "PES_extension_flag", pl[7] & 1, plOff + 7, 1);
                f(h, "PES_header_data_length", hl, plOff + 8, 1);
                auto ts = [&](size_t i, const char* name) {
                    if (i + 5 > pl.size()) return;
                    uint64_t v = (uint64_t{(pl[i] >> 1) & 7u} << 30) | (uint64_t{pl[i + 1]} << 22) |
                                 (static_cast<uint64_t>(pl[i + 2] >> 1) << 15) | (uint64_t{pl[i + 3]} << 7) | (pl[i + 4] >> 1);
                    f(h, name, v, plOff + i, 5, std::format("{} ({:.6f} s)", v, v / 90000.0));
                };
                if (ptsdts & 2) ts(9, "PTS");
                if (ptsdts == 3) ts(14, "DTS");
                h.headerSize = std::min<uint64_t>(9 + hl, pl.size());
            }
        }
        n->addChild("payload", "payload", {plOff, 188 - idx});
    }
    if (L.stride == 204) n->addChild("parity", "Reed-Solomon parity", {pos + 188, 16});
    return n;
}

// Rebuilds the packets of one chunk by walking the file from the chunk's
// first packet; cost is bounded by the chunk's span, not the file.
void expandChunk(Node& n, const ByteSource& src, Layout L, uint16_t pid, uint64_t from, uint64_t last,
                 uint64_t firstNumber, uint64_t count, bool psi) {
    uint64_t pos = from + L.prefix, number = firstNumber, made = 0;
    const uint64_t size = src.size();
    while (made < count && pos - L.prefix <= last && pos < size) {
        if (byteAt(src, pos) != 0x47) {
            pos = resync(src, pos + 1, L);
            continue;
        }
        auto h = src.view(pos, 3);
        if (h.size() < 3) break;
        uint16_t p = static_cast<uint16_t>(((h[1] & 0x1F) << 8) | h[2]);
        if (p == pid) {
            n.add(packetNode(src, L, pos - L.prefix, number++, psi));
            ++made;
        }
        pos += L.stride;
    }
}

void Scan::buildGroups(Node& root) {
    for (uint16_t pid = 0; pid < 8192; ++pid) {
        const auto& ps = pids_[pid];
        if (!ps || ps->count == 0) continue;
        std::string role = pidRole(pid);
        auto& g = root.addChild("group", std::format("PID {}", hex(pid, 4)),
                                {ps->firstPkt, ps->lastPkt + L_.stride - ps->firstPkt});
        g.label = std::format("PID {} ({}), {} packets", hex(pid, 4), role, ps->count);
        g.field("PID", uint64_t{pid}, hex(pid, 4));
        g.field("role", role, role);
        g.field("packets", ps->count, std::to_string(ps->count));
        g.field("continuity_errors", ps->ccErrors, std::to_string(ps->ccErrors));
        if (ps->pesUnits) g.field("pes_units", ps->pesUnits, std::to_string(ps->pesUnits));
        if (ps->havePts) {
            g.field("first_PTS", ps->ptsFirst, std::format("{} ({:.6f} s)", ps->ptsFirst, ps->ptsFirst / 90000.0));
            g.field("last_PTS", ps->ptsMax, std::format("{} ({:.6f} s)", ps->ptsMax, ps->ptsMax / 90000.0));
        }
        if (ps->pcrCount) g.field("pcr_count", ps->pcrCount, std::to_string(ps->pcrCount));
        if (ps->tei) g.field("transport_errors", ps->tei, std::to_string(ps->tei));
        if (ps->scrambled) g.field("scrambled_packets", ps->scrambled, std::to_string(ps->scrambled));
        g.expanded = false;
        const ByteSource* src = &src_;
        Layout L = L_;
        bool psi = psi_[pid];
        auto chunks = ps->chunks;
        g.expand = [src, L, pid, psi, chunks](Node& n) {
            if (chunks.size() == 1) {
                expandChunk(n, *src, L, pid, chunks[0].start, chunks[0].last, 0, chunks[0].n, psi);
                return;
            }
            uint64_t first = 0;
            for (const auto& c : chunks) {
                auto& ch = n.addChild("group", std::format("packets {}-{}", first, first + c.n - 1),
                                      {c.start, c.last + L.stride - c.start});
                ch.field("packets", c.n, std::to_string(c.n));
                ch.expanded = false;
                ch.expand = [src, L, pid, psi, c, first](Node& m) {
                    expandChunk(m, *src, L, pid, c.start, c.last, first, c.n, psi);
                };
                first += c.n;
            }
        };
        if (ps->ccErrors) {
            Diagnostic d;
            d.id = "ts-continuity-error";
            d.severity = Severity::Warning;
            d.title = std::format("{} continuity counter errors on PID {}", ps->ccErrors, hex(pid, 4));
            d.explanation =
                "A jump in the 4-bit continuity counter means packets were lost or reordered between muxer and file. "
                "Decoders see corrupt frames or broken PSI sections at those points, and a remux carries the damage.";
            for (uint64_t o : ps->ccOffsets) d.evidence.push_back(std::format("packet at offset {}", o));
            d.range = ByteRange{ps->ccOffsets.front(), L_.stride};
            for (size_t i = 0; i < out_.streams.size(); ++i)
                if (out_.streams[i].id == pid) d.stream = static_cast<int>(i);
            out_.addDiagnostic(std::move(d), &g);
            // addDiagnostic replaces a missing range with the node's; ours is set.
        }
        if (ps->pesNoPts) {
            Diagnostic d;
            d.id = "ts-pes-no-pts";
            d.severity = Severity::Warning;
            d.title = std::format("{} PES packets without PTS on PID {}", ps->pesNoPts, hex(pid, 4));
            d.explanation =
                "Audio and video PES packets that start an access unit should carry a presentation timestamp. "
                "Without one a player must guess timing, which drifts A/V sync and breaks seeking.";
            for (uint64_t o : ps->noPtsOffsets) d.evidence.push_back(std::format("PES at offset {}", o));
            d.range = ByteRange{ps->noPtsOffsets.front(), 9};
            for (size_t i = 0; i < out_.streams.size(); ++i)
                if (out_.streams[i].id == pid) d.stream = static_cast<int>(i);
            out_.addDiagnostic(std::move(d), &g);
        }
        if (ps->tei) {
            Diagnostic d;
            d.id = "ts-transport-error";
            d.severity = Severity::Warning;
            d.title = std::format("{} packets flagged with transport errors on PID {}", ps->tei, hex(pid, 4));
            d.explanation = "The demodulator marked these packets as uncorrectable; their contents are unreliable.";
            out_.addDiagnostic(std::move(d), &g);
        }
    }
}

void Scan::finish() {
    for (auto& p : pids_)
        if (p) pesFinish(*p);

    auto root = std::make_unique<Node>();
    root->kind = "file";
    root->name = "file";
    root->range = {0, src_.size()};
    root->field("packet_size", L_.stride, std::to_string(L_.stride));
    root->field("packets", packets_, std::to_string(packets_));
    root->field("programs", uint64_t{programs_.size()}, std::to_string(programs_.size()));
    for (auto& t : tables_) {
        if (t.get() == eit_) {
            t->field("sections", eitSections_, std::to_string(eitSections_));
            std::string ids;
            for (uint8_t id : eitTableIds_) ids += (ids.empty() ? "" : ", ") + hex(id);
            t->field("table_ids", ids, ids);
            t->field("sections_decoded", eitDecoded_, std::to_string(eitDecoded_));
        }
        root->add(std::move(t));
    }
    tables_.clear();

    buildStreams(*root);
    buildGroups(*root);

    // Container duration from the PCR span of the first program's PCR PID,
    // falling back to any PID that carries PCR.
    const PidState* pcr = nullptr;
    for (const auto& [num, p] : programs_)
        if (p.pcrPid != kNullPid && pids_[p.pcrPid] && pids_[p.pcrPid]->pcrCount > 1) {
            pcr = pids_[p.pcrPid].get();
            break;
        }
    if (!pcr)
        for (const auto& p : pids_)
            if (p && p->pcrCount > 1) {
                pcr = p.get();
                break;
            }
    if (pcr) {
        out_.containerDurationSec = static_cast<double>(pcr->pcrMax - pcr->pcrFirst) / 27e6;
        root->field("pcr_span", static_cast<int64_t>(pcr->pcrMax - pcr->pcrFirst),
                    std::format("{:.6f} s", *out_.containerDurationSec));
    }

    Node* rootRaw = root.get();
    out_.root = std::move(root);

    if (lostSync_) {
        Diagnostic d;
        d.id = "ts-lost-sync";
        d.severity = Severity::Error;
        d.title = std::format("Lost packet sync {} times, {} bytes skipped", lostSync_, lostBytes_);
        d.explanation =
            "Bytes that are not part of a packet sit where a sync byte (0x47) was expected. Demuxers must hunt for "
            "the next packet, and whatever those bytes held is gone; typical causes are a bad splice, a damaged "
            "capture, or a header prepended by a recorder.";
        for (uint64_t o : lostOffsets_) d.evidence.push_back(std::format("sync lost at offset {}", o));
        d.range = ByteRange{lostOffsets_.empty() ? 0 : lostOffsets_.front(), 1};
        out_.addDiagnostic(std::move(d), rootRaw);
    }
    if (crcFails_) {
        Diagnostic d;
        d.id = "ts-psi-crc";
        d.severity = Severity::Error;
        d.title = std::format("{} PSI sections failed CRC-32", crcFails_);
        d.explanation =
            "A table section whose CRC does not match is corrupt and is discarded by compliant receivers; if every "
            "copy of a PAT or PMT is damaged the program cannot be found at all.";
        for (uint16_t p : crcPids_) d.evidence.push_back(std::format("PID {}", hex(p, 4)));
        for (uint64_t o : crcOffsets_) d.evidence.push_back(std::format("section at offset {}", o));
        d.range = ByteRange{crcOffsets_.front(), 1};
        out_.addDiagnostic(std::move(d), rootRaw);
    }
    if (!patSeen_ && packets_ > 0) {
        Diagnostic d;
        d.id = "ts-no-pat";
        d.severity = Severity::Error;
        d.title = "No Program Association Table found";
        d.explanation = "Without a PAT a demuxer cannot find any program map, so no streams can be identified.";
        out_.addDiagnostic(std::move(d), rootRaw);
    }
    auto absent = [&](uint16_t pid, std::string what, int stream) {
        if (pids_[pid] && pids_[pid]->count) return;
        Diagnostic d;
        d.id = "ts-pid-absent";
        d.severity = Severity::Warning;
        d.title = std::format("PID {} is referenced but never appears", hex(pid, 4));
        d.explanation =
            "A table promises packets on this PID but the file holds none. Players wait for a stream that never "
            "arrives; usually the file was filtered or cut without updating the PSI.";
        d.evidence.push_back(std::move(what));
        d.stream = stream;
        out_.addDiagnostic(std::move(d), rootRaw);
    };
    for (const auto& [num, p] : programs_) {
        absent(p.pmtPid, std::format("PAT lists it as the PMT of program {}", num), -1);
        if (p.pcrPid != kNullPid && !esPids_.contains(p.pcrPid))
            absent(p.pcrPid, std::format("PMT of program {} names it as PCR_PID", num), -1);
    }
    for (size_t i = 0; i < es_.size(); ++i)
        absent(es_[i].pid, std::format("PMT of program {} lists it as an elementary stream", es_[i].program),
               static_cast<int>(i));
    if (truncAt_ != UINT64_MAX) {
        Diagnostic d;
        d.id = "ts-truncated-packet";
        d.severity = Severity::Warning;
        d.title = std::format("Final packet is truncated ({} of {} bytes)", src_.size() - truncAt_, L_.stride);
        d.explanation =
            "The file ends partway through a packet, usually because a recording or download was cut off. The last "
            "access unit of whichever stream it belonged to is incomplete.";
        d.range = ByteRange{truncAt_, src_.size() - truncAt_};
        auto& t = rootRaw->addChild("packet", "truncated packet", *d.range);
        t.truncated = true;
        out_.addDiagnostic(std::move(d), &t);
    }

    if (L_.stride == 192) out_.formatDetail = "M2TS";
    else if (L_.stride == 204) out_.formatDetail = "MPEG-TS (204-byte packets)";
    else out_.formatDetail = "MPEG-TS";
}

class MpegtsParser final : public ContainerParser {
public:
    std::string_view id() const override { return "mpegts"; }

    int probe(const ByteSource& src) const override {
        if (src.size() < 188) return 0;
        Layout L = detect(src, 1024, 5);
        if (!L.found) return 0;
        int run = syncRun(src, L.firstSync, L.stride, 5);
        if (run >= 5) return 95;
        return run >= 2 ? 60 : 25;
    }

    void parse(const ByteSource& src, Analysis& out, const Options& opt) const override {
        out.format = "mpegts";
        Layout L = detect(src, 64 * 1024, 5);
        if (!L.found) {
            out.root = std::make_unique<Node>();
            out.root->kind = "file";
            out.root->name = "file";
            out.root->range = {0, src.size()};
            Diagnostic d;
            d.id = "ts-no-sync";
            d.severity = Severity::Error;
            d.title = "No transport stream packets found";
            d.explanation = "No run of sync bytes at a 188, 192 or 204 byte stride was found near the start.";
            out.addDiagnostic(std::move(d), out.root.get());
            out.formatDetail = "MPEG-TS";
            return;
        }
        Scan(src, out, opt, L).run();
    }
};

}  // namespace

std::unique_ptr<ContainerParser> makeMpegtsParser() { return std::make_unique<MpegtsParser>(); }

}  // namespace strata
