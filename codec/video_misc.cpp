// AV1 (av1C + sequence header OBU), VP9 (vpcC), Dolby Vision configuration,
// and the ISO BMFF colour boxes colr, mdcv and clli.
#include <algorithm>
#include <format>

#include "codec_detail.hpp"

namespace strata::codec {

namespace {

void addColour(Out& o, Summary& s, Bits& b, unsigned width, bool primary, uint64_t* got = nullptr) {
    uint64_t b0 = b.pos();
    uint64_t cp = b.u(width);
    o.add("colour_primaries", cp, std::format("{} ({})", cp, primariesName(cp)), b.range(b0, b.pos()));
    b0 = b.pos();
    uint64_t tc = b.u(width);
    o.add("transfer_characteristics", tc, std::format("{} ({})", tc, transferName(tc)), b.range(b0, b.pos()));
    b0 = b.pos();
    uint64_t mc = b.u(width);
    o.add("matrix_coefficients", mc, std::format("{} ({})", mc, matrixName(mc)), b.range(b0, b.pos()));
    if (got) {
        got[0] = cp;
        got[1] = tc;
        got[2] = mc;
    }
    if (primary && b.ok()) {
        s.primaries = static_cast<int>(cp);
        s.transfer = static_cast<int>(tc);
        s.matrix = static_cast<int>(mc);
    }
}

uint64_t uvlc(Bits& b) {
    unsigned zeros = 0;
    while (b.ok() && !b.flag()) {
        if (++zeros >= 32) return 0;
    }
    return b.u(zeros) + ((uint64_t{1} << zeros) - 1);
}

bool leb128(std::span<const uint8_t> d, size_t& pos, uint64_t& v) {
    v = 0;
    for (int i = 0; i < 8; ++i) {
        if (pos >= d.size()) return false;
        uint8_t c = d[pos++];
        v |= uint64_t(c & 0x7f) << (7 * i);
        if (!(c & 0x80)) return true;
    }
    return false;
}

}  // namespace

void parseAv1SequenceHeader(std::span<const uint8_t> d, uint64_t base, Out o, Summary& s) {
    Bits b(d, base, false);
    uint64_t profile = b.fu(o, "seq_profile", 3, {}, "0 Main, 1 High, 2 Professional");
    b.fflag(o, "still_picture");
    bool reduced = b.fflag(o, "reduced_still_picture_header");
    bool decoderModel = false, initialDelay = false;
    unsigned bufferDelayLen = 0;
    if (reduced) {
        uint64_t lvl = b.fu(o, "seq_level_idx[0]", 5);
        s.level = std::format("{}.{}", 2 + (lvl >> 2), lvl & 3);
    } else {
        if (b.fflag(o, "timing_info_present_flag")) {
            uint64_t units = b.fu(o, "num_units_in_display_tick", 32);
            uint64_t scale = b.fu(o, "time_scale", 32);
            bool equal = b.fflag(o, "equal_picture_interval");
            if (equal) uvlc(b);
            if (units && b.ok()) {
                double fps = static_cast<double>(scale) / static_cast<double>(units);
                o.add("frame_rate", fps, std::format("{:.3f}", fps), {}, "derived: time_scale / num_units_in_display_tick");
                if (equal) s.frameRate = fps;
            }
            decoderModel = b.fflag(o, "decoder_model_info_present_flag");
            if (decoderModel) {
                bufferDelayLen = static_cast<unsigned>(b.u(5)) + 1;
                b.skip(32 + 5 + 5);
            }
        }
        initialDelay = b.fflag(o, "initial_display_delay_present_flag");
        uint64_t ops = b.fu(o, "operating_points_cnt_minus_1", 5);
        for (uint64_t i = 0; i <= ops && b.ok(); ++i) {
            uint64_t idc = b.u(12);
            uint64_t lvl = b.u(5);
            bool tier = lvl > 7 ? b.flag() : false;
            if (i == 0) {
                o.add("operating_point_idc[0]", idc);
                o.add("seq_level_idx[0]", lvl, std::format("{} (Level {}.{})", lvl, 2 + (lvl >> 2), lvl & 3));
                o.add("seq_tier[0]", tier, tier ? "1 (High tier)" : "0 (Main tier)");
                s.level = std::format("{}.{}", 2 + (lvl >> 2), lvl & 3);
                s.tier = tier ? "High" : "Main";
            }
            if (decoderModel && b.flag()) b.skip(2 * bufferDelayLen + 1);
            if (initialDelay && b.flag()) b.skip(4);
        }
    }
    unsigned wb = static_cast<unsigned>(b.u(4)) + 1, hb = static_cast<unsigned>(b.u(4)) + 1;
    uint64_t w = b.fu(o, "max_frame_width_minus_1", wb) + 1;
    uint64_t h = b.fu(o, "max_frame_height_minus_1", hb) + 1;
    if (b.ok()) {
        o.add("max_width", w);
        o.add("max_height", h);
        s.width = static_cast<uint32_t>(w);
        s.height = static_cast<uint32_t>(h);
    }
    bool frameIds = reduced ? false : b.flag();
    if (frameIds) b.skip(7);
    b.skip(3);  // 128x128 superblock, filter intra, intra edge
    if (!reduced) {
        b.skip(4);  // interintra, masked, warped, dual filter
        bool orderHint = b.flag();
        if (orderHint) b.skip(2);
        uint64_t forceSct = b.flag() ? 2 : b.u(1);
        if (forceSct > 0 && !b.flag()) b.skip(1);
        if (orderHint) b.skip(3);
    }
    b.skip(3);  // superres, cdef, restoration
    Out c = o.sub("color_config");
    bool high = b.fflag(c, "high_bitdepth");
    int depth = 8;
    if (profile == 2 && high) depth = b.fflag(c, "twelve_bit") ? 12 : 10;
    else if (high) depth = 10;
    c.add("BitDepth", int64_t{depth});
    bool mono = profile == 1 ? false : b.fflag(c, "mono_chrome");
    uint64_t cp = 2, tc = 2, mc = 2;
    if (b.fflag(c, "color_description_present_flag")) {
        uint64_t got[3];
        addColour(c, s, b, 8, true, got);
        cp = got[0];
        tc = got[1];
        mc = got[2];
    }
    uint64_t sx = 1, sy = 1;
    if (mono) {
        bool full = b.fflag(c, "color_range");
        s.fullRange = full;
    } else if (cp == 1 && tc == 13 && mc == 0) {
        sx = sy = 0;
        s.fullRange = true;
    } else {
        s.fullRange = b.fflag(c, "color_range");
        if (profile == 0) {
            sx = sy = 1;
        } else if (profile == 1) {
            sx = sy = 0;
        } else if (depth == 12) {
            sx = b.u(1);
            sy = sx ? b.u(1) : 0;
        } else {
            sx = 1;
            sy = 0;
        }
        if (sx && sy) b.fu(c, "chroma_sample_position", 2);
    }
    std::string chroma = mono ? "4:0:0" : (sx && sy) ? "4:2:0" : sx ? "4:2:2" : "4:4:4";
    c.add("subsampling", chroma);
    if (b.ok()) {
        s.bitDepth = depth;
        s.chromaFormat = chroma;
        static constexpr const char* names[] = {"Main", "High", "Professional"};
        s.profile = profile < 3 ? names[profile] : std::format("reserved ({})", profile);
    } else {
        s.malformed.push_back("AV1 sequence header truncated");
    }
}

void parseAv1C(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"av1C"});
    if (r.size < 4) {
        s.malformed.push_back("av1C shorter than 4 bytes");
        return;
    }
    Out o(out, "av1C.");
    auto d = src.view(r);
    {
        Bits b(d.first(4), r.offset, false);
        b.fflag(o, "marker");
        b.fu(o, "version", 7);
        b.fu(o, "seq_profile", 3);
        b.fu(o, "seq_level_idx_0", 5);
        b.fflag(o, "seq_tier_0");
        b.fflag(o, "high_bitdepth");
        b.fflag(o, "twelve_bit");
        b.fflag(o, "monochrome");
        b.fflag(o, "chroma_subsampling_x");
        b.fflag(o, "chroma_subsampling_y");
        b.fu(o, "chroma_sample_position", 2);
        b.skip(3);
        if (b.fflag(o, "initial_presentation_delay_present")) b.fu(o, "initial_presentation_delay_minus_one", 4);
    }
    size_t pos = 4;
    for (int n = 0; n < 16 && pos < d.size(); ++n) {
        uint8_t h = d[pos++];
        unsigned type = (h >> 3) & 0xf;
        if (h & 4) ++pos;  // extension header
        uint64_t size = d.size() - std::min(pos, d.size());
        if ((h & 2) && !leb128(d, pos, size)) break;
        if (pos > d.size() || size > d.size() - pos) {
            s.malformed.push_back("av1C configOBU runs past the end of the record");
            break;
        }
        if (type == 1) parseAv1SequenceHeader(d.subspan(pos, size), r.offset + pos, Out(out, "seq."), s);
        pos += size;
    }
}

void parseVpcC(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"vpcC"});
    Out o(out, "vpcC.");
    if (r.size < 12) {
        s.malformed.push_back("vpcC shorter than 12 bytes");
        return;
    }
    Bits b(src.view(r), r.offset, false);
    uint64_t version = b.fu(o, "version", 8);
    b.fu(o, "flags", 24);
    if (version != 1) {
        o.add("note", std::string("vpcC version other than 1 not decoded"));
        return;
    }
    uint64_t prof = b.fu(o, "profile", 8);
    uint64_t lvl = b.fu(o, "level", 8, {}, "level number times 10");
    uint64_t depth = b.fu(o, "bitDepth", 4);
    uint64_t b0 = b.pos();
    uint64_t cs = b.u(3);
    static constexpr const char* sub[] = {"4:2:0 vertical", "4:2:0 colocated", "4:2:2", "4:4:4"};
    o.add("chromaSubsampling", cs, cs < 4 ? sub[cs] : "reserved", b.range(b0, b.pos()));
    bool full = b.fflag(o, "videoFullRangeFlag");
    addColour(o, s, b, 8, true);
    b.fu(o, "codecInitializationDataSize", 16);
    if (b.ok()) {
        s.profile = std::format("Profile {}", prof);
        s.level = std::format("{}.{}", lvl / 10, lvl % 10);
        s.bitDepth = static_cast<int>(depth);
        s.chromaFormat = cs < 2 ? "4:2:0" : cs == 2 ? "4:2:2" : "4:4:4";
        s.fullRange = full;
    }
}

void parseDoviConfig(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"dvcC", "dvvC", "dvwC"});
    Out o(out, "dovi.");
    if (r.size < 5) {
        s.malformed.push_back("Dolby Vision configuration shorter than 5 bytes");
        return;
    }
    Bits b(src.view(r.offset, std::min<uint64_t>(r.size, 24)), r.offset, false);
    b.fu(o, "dv_version_major", 8);
    b.fu(o, "dv_version_minor", 8);
    uint64_t prof = b.fu(o, "dv_profile", 7);
    uint64_t lvl = b.fu(o, "dv_level", 6);
    b.fflag(o, "rpu_present_flag", "reference processing unit (dynamic metadata) present");
    b.fflag(o, "el_present_flag", "enhancement layer present");
    b.fflag(o, "bl_present_flag", "base layer present");
    uint64_t compat = 0;
    if (r.size >= 5) {
        uint64_t b0 = b.pos();
        compat = b.u(4);
        static constexpr const char* names[] = {"none", "HDR10", "SDR", "reserved", "HLG", "reserved", "Blu-ray HDR10"};
        o.add("dv_bl_signal_compatibility_id", compat,
              std::format("{} ({})", compat, compat < 7 ? names[compat] : "reserved"), b.range(b0, b.pos()));
    }
    if (b.ok()) {
        s.dvProfile = static_cast<int>(prof);
        s.dvLevel = static_cast<int>(lvl);
        s.dvCompat = static_cast<int>(compat);
    }
}

void parseColr(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"colr"});
    Out o(out, "colr.");
    Reader rd(src, r);
    std::string type = rd.fourcc();
    if (!rd.ok()) return;
    o.add("colour_type", type, {}, ByteRange{r.offset, 4});
    if (type == "nclx" || type == "nclc") {
        Bits b(src.view(r.offset + 4, type == "nclx" ? 7 : 6), r.offset + 4, false);
        addColour(o, s, b, 16, true);
        if (type == "nclx") s.fullRange = b.fflag(o, "full_range_flag");
    } else if (type == "prof" || type == "rICC") {
        o.add("icc_profile_size", r.size - 4, {}, ByteRange{r.offset + 4, r.size - 4}, "embedded ICC profile");
    }
}

void parseMdcv(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"mdcv", "SmDm"});
    Out o(out, "mdcv.");
    if (r.size < 24) return;
    Bits b(src.view(r.offset, 24), r.offset, false);
    static constexpr const char* comp[] = {"G", "B", "R"};
    for (int c = 0; c < 3; ++c) {
        b.fu(o, std::format("display_primaries_x[{}]", comp[c]), 16, {}, "units of 0.00002");
        b.fu(o, std::format("display_primaries_y[{}]", comp[c]), 16, {}, "units of 0.00002");
    }
    b.fu(o, "white_point_x", 16, {}, "units of 0.00002");
    b.fu(o, "white_point_y", 16, {}, "units of 0.00002");
    uint64_t maxL = b.fu(o, "max_display_mastering_luminance", 32, {}, "units of 0.0001 cd/m2");
    uint64_t minL = b.fu(o, "min_display_mastering_luminance", 32, {}, "units of 0.0001 cd/m2");
    o.add("luminance", std::format("{:g}-{:g} cd/m2", minL / 10000.0, maxL / 10000.0));
    s.hasMasteringDisplay = true;
}

void parseClli(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"clli", "CoLL"});
    Out o(out, "clli.");
    if (r.size < 4) return;
    Bits b(src.view(r.offset, 4), r.offset, false);
    b.fu(o, "max_content_light_level", 16, {}, "MaxCLL, cd/m2");
    b.fu(o, "max_pic_average_light_level", 16, {}, "MaxFALL, cd/m2");
    s.hasContentLight = true;
}

}  // namespace strata::codec
