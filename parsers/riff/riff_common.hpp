// Little-endian field helpers and WAVEFORMATEX decoding shared by the WAVE
// and AVI paths of the RIFF parser.
#pragma once

#include <array>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string>

#include "strata/bytesource.hpp"
#include "strata/model.hpp"

namespace strata::riff {

inline bool isRiffMagic(std::span<const uint8_t> v) {
    if (v.size() < 4) return false;
    std::string m(reinterpret_cast<const char*>(v.data()), 4);
    return m == "RIFF" || m == "RF64" || m == "BW64";
}

inline std::string printableFourcc(std::span<const uint8_t> b) {
    std::string s;
    for (auto c : b) {
        if (c >= 0x20 && c < 0x7f) s += static_cast<char>(c);
        else s += std::format("\\x{:02x}", c);
    }
    return s;
}

// Reads an unsigned LE integer and records it as a field when the read
// succeeded, so a truncated chunk shows exactly the fields it holds.
inline uint64_t uintField(Node& n, Reader& r, const char* name, unsigned bytes) {
    uint64_t p = r.pos();
    uint64_t v = r.uintLE(bytes);
    if (r.ok()) n.field(name, v, std::to_string(v), ByteRange{p, bytes});
    return r.ok() ? v : 0;
}

inline std::string strField(Node& n, Reader& r, const char* name, uint64_t len) {
    uint64_t p = r.pos();
    std::string s = r.str(len);
    if (!r.ok()) return {};
    n.field(name, s, s, ByteRange{p, len});
    return s;
}

inline std::string fccField(Node& n, Reader& r, const char* name) {
    uint64_t p = r.pos();
    std::string s = r.fourcc();
    if (!r.ok()) return {};
    n.field(name, s, s, ByteRange{p, 4});
    return s;
}

inline const char* formatTagName(uint32_t t) {
    switch (t) {
        case 0x0001: return "PCM";
        case 0x0002: return "Microsoft ADPCM";
        case 0x0003: return "IEEE float";
        case 0x0006: return "A-law";
        case 0x0007: return "mu-law";
        case 0x0011: return "IMA ADPCM";
        case 0x0050: return "MPEG audio layer 1/2";
        case 0x0055: return "MPEG audio layer 3";
        case 0x00FF: return "AAC";
        case 0x1610: return "AAC (LATM/ADTS)";
        case 0x2000: return "AC-3";
        case 0x2001: return "DTS";
        case 0xF1AC: return "FLAC";
        case 0xFFFE: return "WAVE_FORMAT_EXTENSIBLE";
        default: return "";
    }
}

inline std::string codecFromTag(uint32_t tag, uint32_t bits) {
    switch (tag) {
        case 0x0001:
            switch (bits) {
                case 8: return "pcm_u8";
                case 16: return "pcm_s16le";
                case 24: return "pcm_s24le";
                case 32: return "pcm_s32le";
                case 64: return "pcm_s64le";
                default: return "pcm";
            }
        case 0x0003: return bits == 64 ? "pcm_f64le" : "pcm_f32le";
        case 0x0002: return "adpcm_ms";
        case 0x0006: return "pcm_alaw";
        case 0x0007: return "pcm_mulaw";
        case 0x0011: return "adpcm_ima_wav";
        case 0x0050: return "mp2";
        case 0x0055: return "mp3";
        case 0x00FF:
        case 0x1610: return "aac";
        case 0x2000: return "ac3";
        case 0x2001: return "dts";
        case 0xF1AC: return "flac";
        default: return std::format("wav_0x{:04x}", tag);
    }
}

inline std::string channelLayoutName(uint32_t mask) {
    struct L { uint32_t m; const char* n; };
    static constexpr std::array<L, 22> known{{
        {0x4, "mono"}, {0x3, "stereo"}, {0xB, "2.1"}, {0x7, "3.0"}, {0x103, "3.0(back)"},
        {0x107, "4.0"}, {0x33, "quad"}, {0x603, "quad(side)"}, {0xF, "3.1"}, {0x10F, "4.1"},
        {0x37, "5.0"}, {0x607, "5.0(side)"}, {0x3F, "5.1"}, {0x60F, "5.1(side)"}, {0x707, "6.0"},
        {0x137, "hexagonal"}, {0x70F, "6.1"}, {0x13F, "6.1(back)"}, {0x637, "7.0"}, {0x63F, "7.1"},
        {0x6CF, "7.1(wide)"}, {0xFF, "7.1(wide-side)"},
    }};
    for (auto& l : known)
        if (l.m == mask) return l.n;
    static constexpr std::array<const char*, 18> spk{"FL", "FR", "FC", "LFE", "BL", "BR", "FLC", "FRC", "BC",
                                                     "SL", "SR", "TC", "TFL", "TFC", "TFR", "TBL", "TBC", "TBR"};
    std::string s;
    for (unsigned i = 0; i < 32; ++i) {
        if (!(mask & (1u << i))) continue;
        if (!s.empty()) s += "+";
        s += i < spk.size() ? spk[i] : std::format("bit{}", i);
    }
    return s;
}

inline std::string defaultLayout(uint32_t channels) {
    switch (channels) {
        case 1: return "mono";
        case 2: return "stereo";
        default: return channels ? std::format("{} channels", channels) : std::string{};
    }
}

// GUIDs are stored with the first three groups little-endian.
inline std::string guidString(std::span<const uint8_t> g) {
    if (g.size() < 16) return {};
    return std::format("{:02X}{:02X}{:02X}{:02X}-{:02X}{:02X}-{:02X}{:02X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}",
                       g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14],
                       g[15]);
}

struct WaveFmt {
    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint32_t avgBytesPerSec = 0;
    uint16_t blockAlign = 0;
    uint16_t bitsPerSample = 0;
    uint16_t validBits = 0;
    uint32_t channelMask = 0;
    std::optional<uint16_t> subFormatTag;
    std::optional<ByteRange> range;
    [[nodiscard]] uint32_t effectiveTag() const { return formatTag == 0xFFFE && subFormatTag ? *subFormatTag : formatTag; }
};

inline WaveFmt decodeWaveFormat(const ByteSource& src, Node& n, uint64_t p, uint64_t e) {
    WaveFmt f;
    f.range = ByteRange{p, e - p};
    Reader r(src, p, e);
    f.formatTag = static_cast<uint16_t>(uintField(n, r, "formatTag", 2));
    if (r.ok() && !n.fields.empty()) {
        const char* nm = formatTagName(f.formatTag);
        n.fields.back().display = std::format("0x{:04x}{}{}", f.formatTag, *nm ? " " : "", nm);
    }
    f.channels = static_cast<uint16_t>(uintField(n, r, "channels", 2));
    f.sampleRate = static_cast<uint32_t>(uintField(n, r, "sampleRate", 4));
    f.avgBytesPerSec = static_cast<uint32_t>(uintField(n, r, "avgBytesPerSec", 4));
    f.blockAlign = static_cast<uint16_t>(uintField(n, r, "blockAlign", 2));
    if (r.remaining() >= 2) f.bitsPerSample = static_cast<uint16_t>(uintField(n, r, "bitsPerSample", 2));
    if (r.remaining() < 2) return f;
    auto cb = uintField(n, r, "cbSize", 2);
    if (f.formatTag == 0xFFFE && cb >= 22 && r.remaining() >= 22) {
        f.validBits = static_cast<uint16_t>(uintField(n, r, "validBitsPerSample", 2));
        auto mp = r.pos();
        f.channelMask = r.u32le();
        if (r.ok())
            n.field("channelMask", uint64_t{f.channelMask},
                    std::format("0x{:x} ({})", f.channelMask, channelLayoutName(f.channelMask)), ByteRange{mp, 4});
        auto gp = r.pos();
        auto g = r.bytes(16);
        if (r.ok() && g.size() == 16) {
            f.subFormatTag = static_cast<uint16_t>(g[0] | (g[1] << 8));
            auto gs = guidString(g);
            const char* nm = formatTagName(*f.subFormatTag);
            auto& fld = n.field("subFormat", gs, std::format("{{{}}}", gs), ByteRange{gp, 16});
            if (*nm) fld.note = std::format("KSDATAFORMAT_SUBTYPE {}", nm);
        }
    }
    return f;
}

}  // namespace strata::riff
