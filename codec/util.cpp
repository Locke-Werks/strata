#include <charconv>
#include <format>

#include "codec_detail.hpp"

namespace strata::codec {

Field& Out::add(std::string_view name, FieldValue v, std::string display, std::optional<ByteRange> r,
                std::string note) {
    Field f;
    f.name = prefix_ + std::string(name);
    f.display = display.empty() ? displayOf(v) : std::move(display);
    f.value = std::move(v);
    f.range = r;
    f.note = std::move(note);
    f_->push_back(std::move(f));
    return f_->back();
}

Bits::Bits(std::span<const uint8_t> raw, uint64_t baseOffset, bool unescape)
    : br_(prepare(raw, baseOffset, unescape)) {}

std::span<const uint8_t> Bits::prepare(std::span<const uint8_t> raw, uint64_t base, bool unescape) {
    buf_.reserve(raw.size());
    map_.reserve(raw.size());
    int zeros = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        uint8_t c = raw[i];
        if (unescape && zeros >= 2 && c == 0x03) {
            zeros = 0;
            continue;
        }
        zeros = (c == 0) ? zeros + 1 : 0;
        buf_.push_back(static_cast<char>(c));
        map_.push_back(base + i);
    }
    return {reinterpret_cast<const uint8_t*>(buf_.data()), buf_.size()};
}

std::optional<ByteRange> Bits::range(uint64_t b0, uint64_t b1) const {
    if (b1 <= b0 || map_.empty()) return std::nullopt;
    uint64_t first = b0 / 8, last = (b1 - 1) / 8;
    if (last >= map_.size()) return std::nullopt;
    return ByteRange{map_[first], map_[last] - map_[first] + 1};
}

bool Bits::moreRbspData() const {
    // The RBSP ends with a stop bit followed by zero bits; anything before that
    // last set bit is still syntax.
    for (size_t i = buf_.size(); i-- > 0;) {
        auto c = static_cast<uint8_t>(buf_[i]);
        if (!c) continue;
        unsigned tz = 0;
        while (!((c >> tz) & 1)) ++tz;
        uint64_t stopBit = i * 8 + (7 - tz);
        return pos() < stopBit;
    }
    return false;
}

uint64_t Bits::fu(Out& o, std::string_view name, unsigned n, std::string display, std::string note) {
    uint64_t b0 = pos();
    uint64_t v = u(n);
    if (ok()) o.add(name, v, std::move(display), range(b0, pos()), std::move(note));
    return v;
}

bool Bits::fflag(Out& o, std::string_view name, std::string note) {
    uint64_t b0 = pos();
    bool v = flag();
    if (ok()) o.add(name, v, {}, range(b0, pos()), std::move(note));
    return v;
}

uint64_t Bits::fue(Out& o, std::string_view name, std::string display, std::string note) {
    uint64_t b0 = pos();
    uint64_t v = ue();
    if (ok()) o.add(name, v, std::move(display), range(b0, pos()), std::move(note));
    return v;
}

int64_t Bits::fse(Out& o, std::string_view name, std::string note) {
    uint64_t b0 = pos();
    int64_t v = se();
    if (ok()) o.add(name, v, {}, range(b0, pos()), std::move(note));
    return v;
}

ByteRange boxPayload(const ByteSource& src, ByteRange r, std::initializer_list<std::string_view> types) {
    if (r.size < 8) return r;
    auto h = src.view(r.offset, 16);
    if (h.size() < 8) return r;
    std::string_view fourcc(reinterpret_cast<const char*>(h.data() + 4), 4);
    bool match = false;
    for (auto t : types) match = match || t == fourcc;
    if (!match) return r;
    uint64_t size = (uint64_t{h[0]} << 24) | (uint64_t{h[1]} << 16) | (uint64_t{h[2]} << 8) | h[3];
    uint64_t header = 8;
    if (size == 1 && h.size() >= 16 && r.size >= 16) {
        size = 0;
        for (int i = 8; i < 16; ++i) size = (size << 8) | h[i];
        header = 16;
    } else if (size == 0) {
        size = r.size;
    }
    if (size < header || size > r.size) return r;
    return {r.offset + header, size - header};
}

std::optional<ByteRange> parseRangeTag(std::string_view s) {
    auto colon = s.find(':');
    if (colon == std::string_view::npos) return std::nullopt;
    uint64_t off = 0, size = 0;
    auto a = std::from_chars(s.data(), s.data() + colon, off);
    auto b = std::from_chars(s.data() + colon + 1, s.data() + s.size(), size);
    if (a.ec != std::errc{} || b.ec != std::errc{} || a.ptr != s.data() + colon || b.ptr != s.data() + s.size())
        return std::nullopt;
    return ByteRange{off, size};
}

const char* primariesName(uint64_t v) {
    switch (v) {
        case 1: return "BT.709";
        case 2: return "unspecified";
        case 4: return "BT.470 System M";
        case 5: return "BT.470 System B/G";
        case 6: return "SMPTE 170M";
        case 7: return "SMPTE 240M";
        case 8: return "Generic film";
        case 9: return "BT.2020";
        case 10: return "SMPTE ST 428-1 (XYZ)";
        case 11: return "SMPTE RP 431-2 (DCI-P3)";
        case 12: return "SMPTE EG 432-1 (Display P3)";
        case 22: return "EBU Tech 3213-E";
        default: return "reserved";
    }
}

const char* transferName(uint64_t v) {
    switch (v) {
        case 1: return "BT.709";
        case 2: return "unspecified";
        case 4: return "Gamma 2.2 (BT.470 M)";
        case 5: return "Gamma 2.8 (BT.470 B/G)";
        case 6: return "SMPTE 170M";
        case 7: return "SMPTE 240M";
        case 8: return "Linear";
        case 9: return "Logarithmic 100:1";
        case 10: return "Logarithmic 316:1";
        case 11: return "IEC 61966-2-4 (xvYCC)";
        case 12: return "BT.1361 extended gamut";
        case 13: return "IEC 61966-2-1 (sRGB)";
        case 14: return "BT.2020 10-bit";
        case 15: return "BT.2020 12-bit";
        case 16: return "SMPTE ST 2084 (PQ)";
        case 17: return "SMPTE ST 428-1";
        case 18: return "ARIB STD-B67 (HLG)";
        default: return "reserved";
    }
}

const char* matrixName(uint64_t v) {
    switch (v) {
        case 0: return "Identity (RGB)";
        case 1: return "BT.709";
        case 2: return "unspecified";
        case 4: return "FCC";
        case 5: return "BT.470 B/G";
        case 6: return "SMPTE 170M";
        case 7: return "SMPTE 240M";
        case 8: return "YCgCo";
        case 9: return "BT.2020 non-constant luminance";
        case 10: return "BT.2020 constant luminance";
        case 11: return "SMPTE ST 2085";
        case 12: return "Chromaticity-derived non-constant";
        case 13: return "Chromaticity-derived constant";
        case 14: return "ICtCp";
        default: return "reserved";
    }
}

std::string chromaName(uint64_t idc) {
    switch (idc) {
        case 0: return "4:0:0";
        case 1: return "4:2:0";
        case 2: return "4:2:2";
        case 3: return "4:4:4";
        default: return std::format("reserved ({})", idc);
    }
}

std::string hdrFormat(const Summary& s) {
    if (s.dvProfile) {
        std::string label = std::format("Dolby Vision profile {}", *s.dvProfile);
        if (s.dvCompat && *s.dvCompat != 0) {
            label += std::format(".{}", *s.dvCompat);
            switch (*s.dvCompat) {
                case 1: label += " (HDR10 compatible)"; break;
                case 2: label += " (SDR compatible)"; break;
                case 4: label += " (HLG compatible)"; break;
                case 6: label += " (Blu-ray HDR10 compatible)"; break;
                default: break;
            }
        }
        if (s.hdr10plus) label += " + HDR10+";
        return label;
    }
    int tc = s.transfer.value_or(2);
    if (tc == 16) return s.hdr10plus ? "HDR10+" : "HDR10";
    if (tc == 18 || s.altTransfer.value_or(0) == 18) return "HLG";
    if (s.hdr10plus) return "HDR10+";
    return "SDR";
}

}  // namespace strata::codec
