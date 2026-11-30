// H.264 / AVC: AVCDecoderConfigurationRecord (ISO/IEC 14496-15 5.3.3), SPS
// and PPS (ITU-T H.264 7.3.2).
#include <format>

#include "codec_detail.hpp"

namespace strata::codec {

namespace {

std::string h264ProfileName(uint64_t p, bool cs1, bool cs3) {
    switch (p) {
        case 66: return cs1 ? "Constrained Baseline" : "Baseline";
        case 77: return "Main";
        case 88: return "Extended";
        case 100: return "High";
        case 110: return cs3 ? "High 10 Intra" : "High 10";
        case 122: return cs3 ? "High 4:2:2 Intra" : "High 4:2:2";
        case 244: return cs3 ? "High 4:4:4 Intra" : "High 4:4:4 Predictive";
        case 44: return "CAVLC 4:4:4 Intra";
        case 83: return "Scalable Baseline";
        case 86: return "Scalable High";
        case 118: return "Multiview High";
        case 128: return "Stereo High";
        case 134: return "MFC High";
        case 135: return "MFC Depth High";
        case 138: return "Multiview Depth High";
        case 139: return "Enhanced Multiview Depth High";
        default: return std::format("unknown ({})", p);
    }
}

std::string h264LevelName(uint64_t level, uint64_t profile, bool cs3) {
    if (level == 9 || (level == 11 && cs3 && (profile == 66 || profile == 77 || profile == 88))) return "1b";
    return std::format("{}.{}", level / 10, level % 10);
}

bool highProfile(uint64_t p) {
    switch (p) {
        case 100: case 110: case 122: case 244: case 44: case 83: case 86:
        case 118: case 128: case 138: case 139: case 134: case 135: return true;
        default: return false;
    }
}

bool sarFromIdc(uint64_t idc, uint32_t& n, uint32_t& d) {
    static constexpr uint32_t t[17][2] = {{0, 0},   {1, 1},   {12, 11}, {10, 11}, {16, 11}, {40, 33},
                                          {24, 11}, {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11},
                                          {64, 33}, {160, 99}, {4, 3},  {3, 2},   {2, 1}};
    if (idc == 0 || idc > 16) return false;
    n = t[idc][0];
    d = t[idc][1];
    return true;
}

void skipScalingList(Bits& b, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size && b.ok(); ++j) {
        if (next != 0) {
            int64_t delta = b.se();
            next = static_cast<int>((last + delta + 256) % 256);
        }
        last = next == 0 ? last : next;
    }
}

void parseHrd(Bits& b, Out o) {
    uint64_t cnt = b.fue(o, "cpb_cnt_minus1");
    if (cnt > 31) return;
    b.fu(o, "bit_rate_scale", 4);
    b.fu(o, "cpb_size_scale", 4);
    for (uint64_t i = 0; i <= cnt && b.ok(); ++i) {
        b.ue();
        b.ue();
        b.flag();
    }
    b.fu(o, "initial_cpb_removal_delay_length_minus1", 5);
    b.fu(o, "cpb_removal_delay_length_minus1", 5);
    b.fu(o, "dpb_output_delay_length_minus1", 5);
    b.fu(o, "time_offset_length", 5);
}

}  // namespace

void parseVuiCommon(Bits& b, Out& o, Summary& s, bool primary) {
    if (b.fflag(o, "aspect_ratio_info_present_flag")) {
        uint64_t b0 = b.pos();
        uint64_t idc = b.u(8);
        uint32_t n = 0, d = 0;
        if (idc == 255) {
            o.add("aspect_ratio_idc", idc, "255 (Extended_SAR)", b.range(b0, b.pos()));
            n = static_cast<uint32_t>(b.fu(o, "sar_width", 16));
            d = static_cast<uint32_t>(b.fu(o, "sar_height", 16));
        } else if (sarFromIdc(idc, n, d)) {
            o.add("aspect_ratio_idc", idc, std::format("{} (SAR {}:{})", idc, n, d), b.range(b0, b.pos()));
        } else {
            o.add("aspect_ratio_idc", idc, std::format("{} (unspecified)", idc), b.range(b0, b.pos()));
        }
        if (primary && n && d && b.ok()) {
            s.sarNum = n;
            s.sarDen = d;
        }
    }
    if (b.fflag(o, "overscan_info_present_flag")) b.fflag(o, "overscan_appropriate_flag");
    if (b.fflag(o, "video_signal_type_present_flag")) {
        static constexpr const char* formats[] = {"Component", "PAL", "NTSC", "SECAM", "MAC", "Unspecified",
                                                  "reserved", "reserved"};
        uint64_t b0 = b.pos();
        uint64_t vf = b.u(3);
        o.add("video_format", vf, std::format("{} ({})", vf, formats[vf & 7]), b.range(b0, b.pos()));
        bool full = b.fflag(o, "video_full_range_flag", "1 = full range (0-255 for 8-bit), 0 = limited");
        if (primary && b.ok()) s.fullRange = full;
        if (b.fflag(o, "colour_description_present_flag")) {
            b0 = b.pos();
            uint64_t cp = b.u(8);
            o.add("colour_primaries", cp, std::format("{} ({})", cp, primariesName(cp)), b.range(b0, b.pos()));
            b0 = b.pos();
            uint64_t tc = b.u(8);
            o.add("transfer_characteristics", tc, std::format("{} ({})", tc, transferName(tc)), b.range(b0, b.pos()));
            b0 = b.pos();
            uint64_t mc = b.u(8);
            o.add("matrix_coefficients", mc, std::format("{} ({})", mc, matrixName(mc)), b.range(b0, b.pos()));
            if (primary && b.ok()) {
                s.primaries = static_cast<int>(cp);
                s.transfer = static_cast<int>(tc);
                s.matrix = static_cast<int>(mc);
            }
        }
    }
    if (b.fflag(o, "chroma_loc_info_present_flag")) {
        b.fue(o, "chroma_sample_loc_type_top_field");
        b.fue(o, "chroma_sample_loc_type_bottom_field");
    }
}

void parseH264Sps(const ByteSource& src, ByteRange nal, Out o, Summary& s, bool primary) {
    auto raw = src.view(nal);
    if (raw.size() < 4) {
        s.malformed.push_back("H.264 SPS shorter than 4 bytes");
        return;
    }
    Bits b(raw.subspan(1), nal.offset + 1, true);
    uint64_t b0 = b.pos();
    uint64_t profile = b.u(8);
    bool cs[6];
    uint64_t c0 = b.pos();
    for (bool& c : cs) c = b.flag();
    auto csRange = b.range(c0, b.pos());
    b.u(2);
    bool cs1 = cs[1], cs3 = cs[3];
    o.add("profile_idc", profile, std::format("{} ({})", profile, h264ProfileName(profile, cs1, cs3)),
          b.range(b0, b0 + 8));
    for (int i = 0; i < 6; ++i) o.add(std::format("constraint_set{}_flag", i), cs[i], {}, csRange);
    b0 = b.pos();
    uint64_t level = b.u(8);
    o.add("level_idc", level, std::format("{} (Level {})", level, h264LevelName(level, profile, cs3)),
          b.range(b0, b.pos()));
    b.fue(o, "seq_parameter_set_id");

    uint64_t chroma = 1;
    bool separate = false;
    uint64_t depthL = 0, depthC = 0;
    if (highProfile(profile)) {
        b0 = b.pos();
        chroma = b.ue();
        o.add("chroma_format_idc", chroma, std::format("{} ({})", chroma, chromaName(chroma)), b.range(b0, b.pos()));
        if (chroma == 3) separate = b.fflag(o, "separate_colour_plane_flag");
        depthL = b.fue(o, "bit_depth_luma_minus8");
        depthC = b.fue(o, "bit_depth_chroma_minus8");
        b.fflag(o, "qpprime_y_zero_transform_bypass_flag");
        if (b.fflag(o, "seq_scaling_matrix_present_flag")) {
            int lists = chroma != 3 ? 8 : 12;
            for (int i = 0; i < lists && b.ok(); ++i)
                if (b.flag()) skipScalingList(b, i < 6 ? 16 : 64);
        }
    }
    b.fue(o, "log2_max_frame_num_minus4");
    uint64_t pocType = b.fue(o, "pic_order_cnt_type");
    if (pocType == 0) {
        b.fue(o, "log2_max_pic_order_cnt_lsb_minus4");
    } else if (pocType == 1) {
        b.fflag(o, "delta_pic_order_always_zero_flag");
        b.fse(o, "offset_for_non_ref_pic");
        b.fse(o, "offset_for_top_to_bottom_field");
        uint64_t n = b.fue(o, "num_ref_frames_in_pic_order_cnt_cycle");
        if (n > 255) {
            s.malformed.push_back("H.264 SPS num_ref_frames_in_pic_order_cnt_cycle out of range");
            return;
        }
        for (uint64_t i = 0; i < n && b.ok(); ++i) b.se();
    }
    b.fue(o, "max_num_ref_frames");
    b.fflag(o, "gaps_in_frame_num_value_allowed_flag");
    uint64_t wMbs = b.fue(o, "pic_width_in_mbs_minus1") + 1;
    uint64_t hMap = b.fue(o, "pic_height_in_map_units_minus1") + 1;
    bool frameMbsOnly = b.fflag(o, "frame_mbs_only_flag", "0 = the stream may carry interlaced fields");
    if (!frameMbsOnly) b.fflag(o, "mb_adaptive_frame_field_flag");
    b.fflag(o, "direct_8x8_inference_flag");
    uint64_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (b.fflag(o, "frame_cropping_flag")) {
        cl = b.fue(o, "frame_crop_left_offset");
        cr = b.fue(o, "frame_crop_right_offset");
        ct = b.fue(o, "frame_crop_top_offset");
        cb = b.fue(o, "frame_crop_bottom_offset");
    }
    if (!b.ok()) {
        s.malformed.push_back("H.264 SPS truncated before picture size");
        return;
    }
    uint64_t cw = wMbs * 16, ch = (2 - (frameMbsOnly ? 1 : 0)) * hMap * 16;
    uint64_t subW = (chroma == 1 || chroma == 2) ? 2 : 1, subH = chroma == 1 ? 2 : 1;
    uint64_t cropX = (chroma == 0 || separate) ? 1 : subW;
    uint64_t cropY = ((chroma == 0 || separate) ? 1 : subH) * (2 - (frameMbsOnly ? 1 : 0));
    uint64_t dw = cw > cropX * (cl + cr) ? cw - cropX * (cl + cr) : 0;
    uint64_t dh = ch > cropY * (ct + cb) ? ch - cropY * (ct + cb) : 0;
    o.add("coded_width", cw, {}, {}, "derived: (pic_width_in_mbs_minus1 + 1) * 16");
    o.add("coded_height", ch, {}, {}, "derived from map units and frame_mbs_only_flag");
    o.add("width", dw, {}, {}, "derived: coded width minus frame cropping");
    o.add("height", dh, {}, {}, "derived: coded height minus frame cropping");
    if (primary) {
        s.profile = h264ProfileName(profile, cs1, cs3);
        s.level = h264LevelName(level, profile, cs3);
        s.chromaFormat = chromaName(chroma);
        s.bitDepth = static_cast<int>(depthL + 8);
        s.bitDepthChroma = static_cast<int>(depthC + 8);
        s.codedWidth = static_cast<uint32_t>(cw);
        s.codedHeight = static_cast<uint32_t>(ch);
        s.width = static_cast<uint32_t>(dw);
        s.height = static_cast<uint32_t>(dh);
    }

    if (!b.fflag(o, "vui_parameters_present_flag")) return;
    Out v = o.sub("vui");
    parseVuiCommon(b, v, s, primary);
    if (b.fflag(v, "timing_info_present_flag")) {
        uint64_t units = b.fu(v, "num_units_in_tick", 32);
        uint64_t scale = b.fu(v, "time_scale", 32);
        bool fixed = b.fflag(v, "fixed_frame_rate_flag");
        if (units && b.ok()) {
            double fps = static_cast<double>(scale) / (2.0 * static_cast<double>(units));
            v.add("frame_rate", fps, std::format("{:.3f}", fps), {},
                  fixed ? "derived: time_scale / (2 * num_units_in_tick)"
                        : "derived: time_scale / (2 * num_units_in_tick); a maximum, since fixed_frame_rate_flag is 0");
            if (primary && fixed) s.frameRate = fps;
        }
    }
    bool nalHrd = b.fflag(v, "nal_hrd_parameters_present_flag");
    if (nalHrd) parseHrd(b, v.sub("nal_hrd"));
    bool vcl = b.fflag(v, "vcl_hrd_parameters_present_flag");
    if (vcl) parseHrd(b, v.sub("vcl_hrd"));
    if (nalHrd || vcl) b.fflag(v, "low_delay_hrd_flag");
    b.fflag(v, "pic_struct_present_flag");
    if (b.fflag(v, "bitstream_restriction_flag")) {
        b.fflag(v, "motion_vectors_over_pic_boundaries_flag");
        b.fue(v, "max_bytes_per_pic_denom");
        b.fue(v, "max_bits_per_mb_denom");
        b.fue(v, "log2_max_mv_length_horizontal");
        b.fue(v, "log2_max_mv_length_vertical");
        b.fue(v, "max_num_reorder_frames", {}, "frames a decoder may hold before output; 0 means no B-frame reordering");
        b.fue(v, "max_dec_frame_buffering");
    }
    if (!b.ok()) s.malformed.push_back("H.264 SPS VUI truncated");
}

void parseH264Pps(const ByteSource& src, ByteRange nal, Out o) {
    auto raw = src.view(nal);
    if (raw.size() < 2) return;
    Bits b(raw.subspan(1), nal.offset + 1, true);
    b.fue(o, "pic_parameter_set_id");
    b.fue(o, "seq_parameter_set_id");
    uint64_t b0 = b.pos();
    bool cabac = b.flag();
    if (b.ok())
        o.add("entropy_coding_mode_flag", cabac, cabac ? "1 (CABAC)" : "0 (CAVLC)", b.range(b0, b.pos()));
    b.fflag(o, "bottom_field_pic_order_in_frame_present_flag");
    uint64_t groups = b.fue(o, "num_slice_groups_minus1");
    if (groups > 0) {
        // Slice group maps (FMO) are Baseline-only and rare; stop rather than
        // decode a map whose size depends on the SPS.
        o.add("note", std::string("slice groups present; remaining PPS fields not decoded"));
        return;
    }
    b.fue(o, "num_ref_idx_l0_default_active_minus1");
    b.fue(o, "num_ref_idx_l1_default_active_minus1");
    b.fflag(o, "weighted_pred_flag");
    b.fu(o, "weighted_bipred_idc", 2);
    b.fse(o, "pic_init_qp_minus26");
    b.fse(o, "pic_init_qs_minus26");
    b.fse(o, "chroma_qp_index_offset");
    b.fflag(o, "deblocking_filter_control_present_flag");
    b.fflag(o, "constrained_intra_pred_flag");
    b.fflag(o, "redundant_pic_cnt_present_flag");
    if (b.ok() && b.moreRbspData()) {
        b.fflag(o, "transform_8x8_mode_flag");
        if (b.fflag(o, "pic_scaling_matrix_present_flag")) return;
        b.fse(o, "second_chroma_qp_index_offset");
    }
}

void parseAvcC(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"avcC"});
    Reader rd(src, r);
    Out o(out, "avcC.");
    auto at = [&](uint64_t n) { return ByteRange{rd.pos(), n}; };
    if (r.size < 7) {
        s.malformed.push_back("avcC shorter than its 7-byte fixed header");
        return;
    }
    o.add("configurationVersion", uint64_t{rd.u8()}, {}, ByteRange{r.offset, 1});
    o.add("AVCProfileIndication", uint64_t{rd.u8()}, {}, ByteRange{r.offset + 1, 1});
    o.add("profile_compatibility", uint64_t{rd.u8()}, {}, ByteRange{r.offset + 2, 1});
    o.add("AVCLevelIndication", uint64_t{rd.u8()}, {}, ByteRange{r.offset + 3, 1});
    uint8_t ls = rd.u8();
    s.nalLengthSize = (ls & 3) + 1;
    o.add("lengthSizeMinusOne", uint64_t(ls & 3), std::format("{} ({}-byte NAL lengths)", ls & 3, (ls & 3) + 1),
          ByteRange{r.offset + 4, 1});
    auto range = at(1);
    unsigned nSps = rd.u8() & 0x1f;
    o.add("numOfSequenceParameterSets", uint64_t{nSps}, {}, range);
    for (unsigned i = 0; i < nSps && rd.ok(); ++i) {
        uint16_t len = rd.u16be();
        ByteRange nal{rd.pos(), len};
        rd.skip(len);
        if (!rd.ok()) break;
        o.add(std::format("sps[{}].length", i), uint64_t{len}, {}, ByteRange{nal.offset - 2, 2});
        parseH264Sps(src, nal, Out(out, i == 0 ? "sps." : std::format("sps[{}].", i)), s, i == 0);
    }
    range = at(1);
    unsigned nPps = rd.u8();
    if (rd.ok()) o.add("numOfPictureParameterSets", uint64_t{nPps}, {}, range);
    for (unsigned i = 0; i < nPps && rd.ok(); ++i) {
        uint16_t len = rd.u16be();
        ByteRange nal{rd.pos(), len};
        rd.skip(len);
        if (!rd.ok()) break;
        parseH264Pps(src, nal, Out(out, i == 0 ? "pps." : std::format("pps[{}].", i)));
    }
    if (!rd.ok()) {
        s.malformed.push_back("avcC parameter set list runs past the end of the record");
        return;
    }
    // High profile extension; old muxers omit it, so absence is not damage.
    uint8_t prof = src.view(r.offset + 1, 1).empty() ? 0 : src.view(r.offset + 1, 1)[0];
    if (highProfile(prof) && rd.remaining() >= 4) {
        uint64_t p = rd.pos();
        uint8_t a = rd.u8(), bd = rd.u8(), cd = rd.u8();
        o.add("chroma_format", uint64_t(a & 3), chromaName(a & 3), ByteRange{p, 1});
        o.add("bit_depth_luma_minus8", uint64_t(bd & 7), {}, ByteRange{p + 1, 1});
        o.add("bit_depth_chroma_minus8", uint64_t(cd & 7), {}, ByteRange{p + 2, 1});
    }
}

}  // namespace strata::codec
