// HEVC: HEVCDecoderConfigurationRecord (ISO/IEC 14496-15 8.3.3), VPS, SPS,
// PPS (ITU-T H.265 7.3.2) and the SEI messages that carry HDR metadata.
#include <algorithm>
#include <format>

#include "codec_detail.hpp"

namespace strata::codec {

std::string hevcProfileName(uint64_t idc) {
    switch (idc) {
        case 1: return "Main";
        case 2: return "Main 10";
        case 3: return "Main Still Picture";
        case 4: return "Format Range Extensions";
        case 5: return "High Throughput";
        case 6: return "Multiview Main";
        case 7: return "Scalable Main";
        case 8: return "3D Main";
        case 9: return "Screen Content Coding";
        case 10: return "Scalable Format Range Extensions";
        case 11: return "High Throughput Screen Content Coding";
        default: return std::format("unknown ({})", idc);
    }
}

namespace {

std::string hevcLevelName(uint64_t idc) {
    // general_level_idc is 30 times the level number.
    if (idc % 30 == 0) return std::format("{}", idc / 30);
    return std::format("{}.{}", idc / 30, (idc % 30) / 3);
}

const char* nalTypeName(unsigned t) {
    switch (t) {
        case 32: return "VPS";
        case 33: return "SPS";
        case 34: return "PPS";
        case 39: return "SEI prefix";
        case 40: return "SEI suffix";
        default: return "other";
    }
}

void parseScalingListData(Bits& b) {
    for (int sizeId = 0; sizeId < 4 && b.ok(); ++sizeId) {
        for (int matrixId = 0; matrixId < 6 && b.ok(); matrixId += (sizeId == 3) ? 3 : 1) {
            if (!b.flag()) {
                b.ue();
            } else {
                int coefNum = std::min(64, 1 << (4 + (sizeId << 1)));
                if (sizeId > 1) b.se();
                for (int i = 0; i < coefNum && b.ok(); ++i) b.se();
            }
        }
    }
}

// Returns false on out-of-range syntax.
bool parseStRefPicSet(Bits& b, unsigned idx, unsigned num, std::vector<unsigned>& numDelta) {
    bool interPred = idx != 0 ? b.flag() : false;
    if (interPred) {
        if (idx == num) return false;  // delta_idx only appears in slice headers
        b.flag();
        b.ue();
        unsigned ref = idx - 1;
        unsigned count = 0;
        for (unsigned j = 0; j <= numDelta[ref] && b.ok(); ++j) {
            bool used = b.flag();
            bool use = used ? true : b.flag();
            if (use) ++count;
        }
        numDelta[idx] = count;
    } else {
        uint64_t neg = b.ue(), pos = b.ue();
        if (neg > 16 || pos > 16) return false;
        for (uint64_t i = 0; i < neg + pos && b.ok(); ++i) {
            b.ue();
            b.flag();
        }
        numDelta[idx] = static_cast<unsigned>(neg + pos);
    }
    return b.ok();
}

}  // namespace

void parseHevcPtl(Bits& b, Out& o, Summary* s, unsigned maxSub) {
    Out p = o.sub("general");
    b.fu(p, "profile_space", 2);
    uint64_t b0 = b.pos();
    bool tier = b.flag();
    if (b.ok()) p.add("tier_flag", tier, tier ? "1 (High tier)" : "0 (Main tier)", b.range(b0, b.pos()));
    b0 = b.pos();
    uint64_t prof = b.u(5);
    if (b.ok()) p.add("profile_idc", prof, std::format("{} ({})", prof, hevcProfileName(prof)), b.range(b0, b.pos()));
    b.fu(p, "profile_compatibility_flags", 32, {}, "bit j set: decodable by profile j");
    b.fflag(p, "progressive_source_flag");
    b.fflag(p, "interlaced_source_flag");
    b.fflag(p, "non_packed_constraint_flag");
    b.fflag(p, "frame_only_constraint_flag");
    b.skip(44);
    b0 = b.pos();
    uint64_t level = b.u(8);
    if (b.ok()) p.add("level_idc", level, std::format("{} (Level {})", level, hevcLevelName(level)), b.range(b0, b.pos()));
    if (s && b.ok()) {
        s->profile = hevcProfileName(prof);
        s->level = hevcLevelName(level);
        s->tier = tier ? "High" : "Main";
    }
    bool profPresent[8] = {}, levelPresent[8] = {};
    for (unsigned i = 0; i < maxSub; ++i) {
        profPresent[i] = b.flag();
        levelPresent[i] = b.flag();
    }
    if (maxSub > 0)
        for (unsigned i = maxSub; i < 8; ++i) b.skip(2);
    for (unsigned i = 0; i < maxSub; ++i) {
        if (profPresent[i]) b.skip(88);
        if (levelPresent[i]) b.skip(8);
    }
}

void parseHevcVps(const ByteSource& src, ByteRange nal, Out o) {
    auto raw = src.view(nal);
    if (raw.size() < 3) return;
    Bits b(raw.subspan(2), nal.offset + 2, true);
    b.fu(o, "vps_video_parameter_set_id", 4);
    b.fflag(o, "vps_base_layer_internal_flag");
    b.fflag(o, "vps_base_layer_available_flag");
    b.fu(o, "vps_max_layers_minus1", 6);
    unsigned maxSub = static_cast<unsigned>(b.fu(o, "vps_max_sub_layers_minus1", 3));
    b.fflag(o, "vps_temporal_id_nesting_flag");
    b.skip(16);
    parseHevcPtl(b, o, nullptr, maxSub);
    bool ordering = b.fflag(o, "vps_sub_layer_ordering_info_present_flag");
    for (unsigned i = ordering ? 0 : maxSub; i <= maxSub && b.ok(); ++i) {
        b.ue();
        b.ue();
        b.ue();
    }
    uint64_t maxLayerId = b.fu(o, "vps_max_layer_id", 6);
    uint64_t sets = b.fue(o, "vps_num_layer_sets_minus1");
    if (sets > 1023) return;
    for (uint64_t i = 1; i <= sets && b.ok(); ++i) b.skip(maxLayerId + 1);
    if (b.fflag(o, "vps_timing_info_present_flag")) {
        uint64_t units = b.fu(o, "vps_num_units_in_tick", 32);
        uint64_t scale = b.fu(o, "vps_time_scale", 32);
        if (units && b.ok()) {
            double fps = static_cast<double>(scale) / static_cast<double>(units);
            o.add("frame_rate", fps, std::format("{:.3f}", fps), {}, "derived: vps_time_scale / vps_num_units_in_tick");
        }
    }
}

void parseHevcSps(const ByteSource& src, ByteRange nal, Out o, Summary& s, bool primary) {
    auto raw = src.view(nal);
    if (raw.size() < 4) {
        s.malformed.push_back("HEVC SPS shorter than 4 bytes");
        return;
    }
    Bits b(raw.subspan(2), nal.offset + 2, true);
    b.fu(o, "sps_video_parameter_set_id", 4);
    unsigned maxSub = static_cast<unsigned>(b.fu(o, "sps_max_sub_layers_minus1", 3));
    b.fflag(o, "sps_temporal_id_nesting_flag");
    parseHevcPtl(b, o, primary ? &s : nullptr, maxSub);
    b.fue(o, "sps_seq_parameter_set_id");
    uint64_t b0 = b.pos();
    uint64_t chroma = b.ue();
    if (b.ok())
        o.add("chroma_format_idc", chroma, std::format("{} ({})", chroma, chromaName(chroma)), b.range(b0, b.pos()));
    bool separate = false;
    if (chroma == 3) separate = b.fflag(o, "separate_colour_plane_flag");
    uint64_t w = b.fue(o, "pic_width_in_luma_samples");
    uint64_t h = b.fue(o, "pic_height_in_luma_samples");
    uint64_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (b.fflag(o, "conformance_window_flag")) {
        cl = b.fue(o, "conf_win_left_offset");
        cr = b.fue(o, "conf_win_right_offset");
        ct = b.fue(o, "conf_win_top_offset");
        cb = b.fue(o, "conf_win_bottom_offset");
    }
    uint64_t dl = b.fue(o, "bit_depth_luma_minus8");
    uint64_t dc = b.fue(o, "bit_depth_chroma_minus8");
    if (!b.ok() || chroma > 3 || w > 65536 || h > 65536) {
        s.malformed.push_back("HEVC SPS truncated or out of range before picture size");
        return;
    }
    uint64_t subW = (chroma == 1 || chroma == 2) && !separate ? 2 : 1;
    uint64_t subH = chroma == 1 && !separate ? 2 : 1;
    uint64_t dw = w > subW * (cl + cr) ? w - subW * (cl + cr) : 0;
    uint64_t dh = h > subH * (ct + cb) ? h - subH * (ct + cb) : 0;
    o.add("width", dw, {}, {}, "derived: pic_width_in_luma_samples minus conformance window");
    o.add("height", dh, {}, {}, "derived: pic_height_in_luma_samples minus conformance window");
    if (primary) {
        s.chromaFormat = chromaName(chroma);
        s.bitDepth = static_cast<int>(dl + 8);
        s.bitDepthChroma = static_cast<int>(dc + 8);
        s.codedWidth = static_cast<uint32_t>(w);
        s.codedHeight = static_cast<uint32_t>(h);
        s.width = static_cast<uint32_t>(dw);
        s.height = static_cast<uint32_t>(dh);
    }
    uint64_t pocBits = b.fue(o, "log2_max_pic_order_cnt_lsb_minus4") + 4;
    bool ordering = b.fflag(o, "sps_sub_layer_ordering_info_present_flag");
    for (unsigned i = ordering ? 0 : maxSub; i <= maxSub && b.ok(); ++i) {
        if (i == maxSub) {
            b.fue(o, "sps_max_dec_pic_buffering_minus1");
            b.fue(o, "sps_max_num_reorder_pics", {}, "frames a decoder may hold before output");
            b.fue(o, "sps_max_latency_increase_plus1");
        } else {
            b.ue();
            b.ue();
            b.ue();
        }
    }
    b.fue(o, "log2_min_luma_coding_block_size_minus3");
    b.fue(o, "log2_diff_max_min_luma_coding_block_size");
    b.fue(o, "log2_min_luma_transform_block_size_minus2");
    b.fue(o, "log2_diff_max_min_luma_transform_block_size");
    b.fue(o, "max_transform_hierarchy_depth_inter");
    b.fue(o, "max_transform_hierarchy_depth_intra");
    if (b.fflag(o, "scaling_list_enabled_flag"))
        if (b.fflag(o, "sps_scaling_list_data_present_flag")) parseScalingListData(b);
    b.fflag(o, "amp_enabled_flag");
    b.fflag(o, "sample_adaptive_offset_enabled_flag");
    if (b.fflag(o, "pcm_enabled_flag")) {
        b.skip(8);
        b.ue();
        b.ue();
        b.flag();
    }
    uint64_t nSets = b.fue(o, "num_short_term_ref_pic_sets");
    if (nSets > 64 || pocBits > 16) {
        s.malformed.push_back("HEVC SPS reference picture set count out of range");
        return;
    }
    std::vector<unsigned> numDelta(nSets + 1, 0);
    for (unsigned i = 0; i < nSets; ++i)
        if (!parseStRefPicSet(b, i, static_cast<unsigned>(nSets), numDelta)) {
            s.malformed.push_back("HEVC SPS short-term reference picture set malformed");
            return;
        }
    if (b.fflag(o, "long_term_ref_pics_present_flag")) {
        uint64_t n = b.fue(o, "num_long_term_ref_pics_sps");
        if (n > 32) return;
        for (uint64_t i = 0; i < n && b.ok(); ++i) {
            b.skip(pocBits);
            b.flag();
        }
    }
    b.fflag(o, "sps_temporal_mvp_enabled_flag");
    b.fflag(o, "strong_intra_smoothing_enabled_flag");
    if (!b.fflag(o, "vui_parameters_present_flag")) return;
    Out v = o.sub("vui");
    parseVuiCommon(b, v, s, primary);
    b.fflag(v, "neutral_chroma_indication_flag");
    b.fflag(v, "field_seq_flag");
    b.fflag(v, "frame_field_info_present_flag");
    if (b.fflag(v, "default_display_window_flag")) {
        b.fue(v, "def_disp_win_left_offset");
        b.fue(v, "def_disp_win_right_offset");
        b.fue(v, "def_disp_win_top_offset");
        b.fue(v, "def_disp_win_bottom_offset");
    }
    if (b.fflag(v, "vui_timing_info_present_flag")) {
        uint64_t units = b.fu(v, "vui_num_units_in_tick", 32);
        uint64_t scale = b.fu(v, "vui_time_scale", 32);
        if (units && b.ok()) {
            double fps = static_cast<double>(scale) / static_cast<double>(units);
            v.add("frame_rate", fps, std::format("{:.3f}", fps), {}, "derived: vui_time_scale / vui_num_units_in_tick");
            if (primary) s.frameRate = fps;
        }
    }
    if (!b.ok()) s.malformed.push_back("HEVC SPS VUI truncated");
}

void parseHevcPps(const ByteSource& src, ByteRange nal, Out o) {
    auto raw = src.view(nal);
    if (raw.size() < 3) return;
    Bits b(raw.subspan(2), nal.offset + 2, true);
    b.fue(o, "pps_pic_parameter_set_id");
    b.fue(o, "pps_seq_parameter_set_id");
    b.fflag(o, "dependent_slice_segments_enabled_flag");
    b.fflag(o, "output_flag_present_flag");
    b.fu(o, "num_extra_slice_header_bits", 3);
    b.fflag(o, "sign_data_hiding_enabled_flag");
    b.fflag(o, "cabac_init_present_flag");
    b.fue(o, "num_ref_idx_l0_default_active_minus1");
    b.fue(o, "num_ref_idx_l1_default_active_minus1");
    b.fse(o, "init_qp_minus26");
    b.fflag(o, "constrained_intra_pred_flag");
    b.fflag(o, "transform_skip_enabled_flag");
    if (b.fflag(o, "cu_qp_delta_enabled_flag")) b.fue(o, "diff_cu_qp_delta_depth");
    b.fse(o, "pps_cb_qp_offset");
    b.fse(o, "pps_cr_qp_offset");
    b.fflag(o, "pps_slice_chroma_qp_offsets_present_flag");
    b.fflag(o, "weighted_pred_flag");
    b.fflag(o, "weighted_bipred_flag");
    b.fflag(o, "transquant_bypass_enabled_flag");
    b.fflag(o, "tiles_enabled_flag");
    b.fflag(o, "entropy_coding_sync_enabled_flag", "1 = wavefront parallel processing");
}

void parseHevcSei(const ByteSource& src, ByteRange nal, Out o, Summary& s) {
    auto raw = src.view(nal);
    if (raw.size() < 3) return;
    Bits b(raw.subspan(2), nal.offset + 2, true);
    for (int msg = 0; msg < 64 && b.ok() && b.moreRbspData(); ++msg) {
        uint64_t type = 0, size = 0;
        for (int i = 0; i < 16 && b.ok(); ++i) {
            uint64_t c = b.u(8);
            type += c;
            if (c != 0xff) break;
        }
        for (int i = 0; i < 4096 && b.ok(); ++i) {
            uint64_t c = b.u(8);
            size += c;
            if (c != 0xff) break;
        }
        if (!b.ok() || b.pos() % 8 != 0) return;
        uint64_t start = b.pos() / 8;
        if (start + size > b.size()) {
            s.malformed.push_back("HEVC SEI payload runs past the NAL unit");
            return;
        }
        Bits p(b.data().subspan(start, size), 0, false);
        // Payload bits map onto the parent buffer, so field ranges come from b.
        auto rng = [&](uint64_t b0, uint64_t b1) { return b.range(start * 8 + b0, start * 8 + b1); };
        auto rd = [&](Out& out, std::string_view name, unsigned n, std::string note = {}) {
            uint64_t b0 = p.pos();
            uint64_t v = p.u(n);
            if (p.ok()) out.add(name, v, {}, rng(b0, p.pos()), std::move(note));
            return v;
        };
        if (type == 137 && size >= 24) {
            Out m = o.sub("mastering_display_colour_volume");
            static constexpr const char* comp[] = {"G", "B", "R"};
            for (int c = 0; c < 3; ++c) {
                rd(m, std::format("display_primaries_x[{}]", comp[c]), 16, "units of 0.00002");
                rd(m, std::format("display_primaries_y[{}]", comp[c]), 16, "units of 0.00002");
            }
            rd(m, "white_point_x", 16, "units of 0.00002");
            rd(m, "white_point_y", 16, "units of 0.00002");
            uint64_t maxL = rd(m, "max_display_mastering_luminance", 32, "units of 0.0001 cd/m2");
            uint64_t minL = rd(m, "min_display_mastering_luminance", 32, "units of 0.0001 cd/m2");
            if (p.ok()) {
                m.add("luminance", std::format("{:g}-{:g} cd/m2", minL / 10000.0, maxL / 10000.0));
                s.hasMasteringDisplay = true;
            }
        } else if (type == 144 && size >= 4) {
            Out m = o.sub("content_light_level_info");
            rd(m, "max_content_light_level", 16, "MaxCLL, cd/m2");
            rd(m, "max_pic_average_light_level", 16, "MaxFALL, cd/m2");
            if (p.ok()) s.hasContentLight = true;
        } else if (type == 147 && size >= 1) {
            Out m = o.sub("alternative_transfer_characteristics");
            uint64_t b0 = p.pos();
            uint64_t tc = p.u(8);
            m.add("preferred_transfer_characteristics", tc, std::format("{} ({})", tc, transferName(tc)), rng(b0, p.pos()));
            s.altTransfer = static_cast<int>(tc);
        } else if (type == 4 && size >= 6) {
            uint64_t country = p.u(8);
            uint64_t provider = p.u(16);
            uint64_t oriented = p.u(16);
            uint64_t app = p.u(8);
            if (country == 0xB5 && provider == 0x003C && oriented == 0x0001 && app == 4) {
                o.add("hdr10plus", true, "SMPTE ST 2094-40 dynamic metadata (HDR10+)", rng(0, size * 8));
                s.hdr10plus = true;
            } else {
                o.add(std::format("sei[{}].user_data_registered_itu_t_t35", msg),
                      std::format("country 0x{:02X} provider 0x{:04X}", country, provider), {}, rng(0, size * 8));
            }
        } else {
            o.add(std::format("sei[{}].payloadType", msg), type, {}, rng(0, size * 8),
                  type == 5 ? "user_data_unregistered (often encoder settings)" : std::string{});
        }
        b.skip(size * 8);
    }
}

void parseHvcC(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"hvcC"});
    if (r.size < 23) {
        s.malformed.push_back("hvcC shorter than its 23-byte fixed header");
        return;
    }
    Out o(out, "hvcC.");
    {
        Bits b(src.view(r.offset, 23), r.offset, false);
        b.fu(o, "configurationVersion", 8);
        b.fu(o, "general_profile_space", 2);
        b.fflag(o, "general_tier_flag");
        uint64_t b0 = b.pos();
        uint64_t prof = b.u(5);
        o.add("general_profile_idc", prof, std::format("{} ({})", prof, hevcProfileName(prof)), b.range(b0, b.pos()));
        b.fu(o, "general_profile_compatibility_flags", 32);
        b.fu(o, "general_constraint_indicator_flags", 48);
        b.fu(o, "general_level_idc", 8);
        b.skip(4);
        b.fu(o, "min_spatial_segmentation_idc", 12);
        b.skip(6);
        b.fu(o, "parallelismType", 2);
        b.skip(6);
        b0 = b.pos();
        uint64_t cf = b.u(2);
        o.add("chromaFormat", cf, chromaName(cf), b.range(b0, b.pos()));
        b.skip(5);
        b.fu(o, "bitDepthLumaMinus8", 3);
        b.skip(5);
        b.fu(o, "bitDepthChromaMinus8", 3);
        b.fu(o, "avgFrameRate", 16, {}, "frames per 256 seconds; 0 = unspecified");
        b.fu(o, "constantFrameRate", 2);
        b.fu(o, "numTemporalLayers", 3);
        b.fflag(o, "temporalIdNested");
        b0 = b.pos();
        uint64_t ls = b.u(2);
        o.add("lengthSizeMinusOne", ls, std::format("{} ({}-byte NAL lengths)", ls, ls + 1), b.range(b0, b.pos()));
        s.nalLengthSize = static_cast<int>(ls + 1);
    }
    Reader rd(src, r.offset + 22, r.end());
    unsigned arrays = rd.u8();
    o.add("numOfArrays", uint64_t{arrays}, {}, ByteRange{r.offset + 22, 1});
    int sps = 0, pps = 0, vps = 0, sei = 0;
    for (unsigned a = 0; a < arrays && rd.ok(); ++a) {
        uint8_t hdr = rd.u8();
        unsigned type = hdr & 0x3f;
        uint16_t n = rd.u16be();
        for (unsigned i = 0; i < n && rd.ok(); ++i) {
            uint16_t len = rd.u16be();
            ByteRange nal{rd.pos(), len};
            rd.skip(len);
            if (!rd.ok()) break;
            auto pre = [](const char* base, int k) { return k == 0 ? std::format("{}.", base) : std::format("{}[{}].", base, k); };
            switch (type) {
                case 32: parseHevcVps(src, nal, Out(out, pre("vps", vps++))); break;
                case 33: {
                    int k = sps++;
                    parseHevcSps(src, nal, Out(out, pre("sps", k)), s, k == 0);
                    break;
                }
                case 34: parseHevcPps(src, nal, Out(out, pre("pps", pps++))); break;
                case 39:
                case 40: parseHevcSei(src, nal, Out(out, pre("sei", sei++)), s); break;
                default:
                    o.add(std::format("array[{}].nal", a), uint64_t{type}, std::format("{} ({})", type, nalTypeName(type)), nal);
            }
        }
    }
    if (!rd.ok()) s.malformed.push_back("hvcC NAL arrays run past the end of the record");
}

void scanSampleSei(const ByteSource& src, ByteRange sample, bool hevc, std::vector<Field>& out, Summary& s) {
    if (s.nalLengthSize < 1 || s.nalLengthSize > 4) return;
    Reader rd(src, sample);
    int sei = 0;
    for (int n = 0; n < 64 && rd.remaining() > static_cast<uint64_t>(s.nalLengthSize); ++n) {
        uint64_t len = rd.uintBE(static_cast<unsigned>(s.nalLengthSize));
        if (!rd.ok() || len == 0 || len > rd.remaining()) return;
        ByteRange nal{rd.pos(), len};
        auto h = src.view(nal.offset, 1);
        rd.skip(len);
        if (h.empty()) return;
        unsigned type = hevc ? (h[0] >> 1) & 0x3f : h[0] & 0x1f;
        if (hevc && (type == 39 || type == 40)) {
            parseHevcSei(src, nal, Out(out, std::format("sample0.sei[{}].", sei++)), s);
        } else if (hevc && type < 32) {
            break;  // VCL data: the prefix SEI is all behind us
        } else if (!hevc && type >= 1 && type <= 5) {
            break;
        }
    }
}

}  // namespace strata::codec
