// Audio configuration: esds / AudioSpecificConfig (ISO/IEC 14496-1 and -3),
// dOps / OpusHead, dfLa / fLaC STREAMINFO, AC-3 dac3 and E-AC-3 dec3
// (ETSI TS 102 366 Annex F).
#include <algorithm>
#include <format>

#include "codec_detail.hpp"

namespace strata::codec {

namespace {

constexpr uint32_t kAacRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                    22050, 16000, 12000, 11025, 8000,  7350};

const char* aotName(uint64_t aot) {
    switch (aot) {
        case 1: return "AAC Main";
        case 2: return "AAC LC";
        case 3: return "AAC SSR";
        case 4: return "AAC LTP";
        case 5: return "SBR (HE-AAC)";
        case 6: return "AAC Scalable";
        case 17: return "ER AAC LC";
        case 19: return "ER AAC LTP";
        case 20: return "ER AAC Scalable";
        case 22: return "ER BSAC";
        case 23: return "ER AAC LD";
        case 29: return "PS (HE-AAC v2)";
        case 32: return "MPEG-1/2 Layer-1";
        case 33: return "MPEG-1/2 Layer-2";
        case 34: return "MPEG-1/2 Layer-3";
        case 39: return "ER AAC ELD";
        case 42: return "USAC";
        default: return "other";
    }
}

const char* channelConfigName(uint64_t c) {
    switch (c) {
        case 0: return "defined in program_config_element";
        case 1: return "mono";
        case 2: return "stereo";
        case 3: return "3.0";
        case 4: return "4.0";
        case 5: return "5.0";
        case 6: return "5.1";
        case 7: return "7.1";
        default: return "reserved";
    }
}

uint32_t aacChannels(uint64_t c) {
    static constexpr uint32_t n[] = {0, 1, 2, 3, 4, 5, 6, 8};
    return c < 8 ? n[c] : 0;
}

uint64_t readAot(Bits& b) {
    uint64_t aot = b.u(5);
    if (aot == 31) aot = 32 + b.u(6);
    return aot;
}

uint64_t readRate(Bits& b, Out& o, std::string_view name) {
    uint64_t b0 = b.pos();
    uint64_t idx = b.u(4);
    uint64_t rate = 0;
    if (idx == 15) rate = b.u(24);
    else if (idx < 13) rate = kAacRates[idx];
    if (b.ok()) o.add(name, rate, std::format("{} Hz", rate), b.range(b0, b.pos()), std::format("index {}", idx));
    return rate;
}

uint32_t ac3Channels(uint64_t acmod, bool lfe) {
    static constexpr uint32_t n[] = {2, 1, 2, 3, 3, 4, 4, 5};
    return n[acmod & 7] + (lfe ? 1 : 0);
}

const char* acmodName(uint64_t acmod) {
    static constexpr const char* n[] = {"1+1 (dual mono)", "1/0 (C)", "2/0 (L R)", "3/0 (L C R)",
                                        "2/1 (L R S)", "3/1 (L C R S)", "2/2 (L R SL SR)", "3/2 (L C R SL SR)"};
    return n[acmod & 7];
}

}  // namespace

void parseAudioSpecificConfig(const ByteSource& src, ByteRange r, Out o, Summary& s) {
    auto d = src.view(r.offset, std::min<uint64_t>(r.size, 64));
    if (d.empty()) return;
    Bits b(d, r.offset, false);
    uint64_t b0 = b.pos();
    uint64_t aot = readAot(b);
    o.add("audioObjectType", aot, std::format("{} ({})", aot, aotName(aot)), b.range(b0, b.pos()));
    uint64_t rate = readRate(b, o, "samplingFrequency");
    b0 = b.pos();
    uint64_t chan = b.u(4);
    if (b.ok())
        o.add("channelConfiguration", chan, std::format("{} ({})", chan, channelConfigName(chan)), b.range(b0, b.pos()));
    uint64_t extRate = 0;
    bool sbr = false, ps = false;
    uint64_t coreAot = aot;
    if (aot == 5 || aot == 29) {
        sbr = true;
        ps = aot == 29;
        extRate = readRate(b, o, "extensionSamplingFrequency");
        b0 = b.pos();
        coreAot = readAot(b);
        o.add("coreAudioObjectType", coreAot, std::format("{} ({})", coreAot, aotName(coreAot)), b.range(b0, b.pos()));
    }
    bool ga = coreAot == 1 || coreAot == 2 || coreAot == 3 || coreAot == 4 || coreAot == 6 || coreAot == 7 ||
              coreAot == 17 || (coreAot >= 19 && coreAot <= 23);
    if (ga) {
        b.fflag(o, "frameLengthFlag", "0 = 1024 samples per frame, 1 = 960");
        if (b.fflag(o, "dependsOnCoreCoder")) b.fu(o, "coreCoderDelay", 14);
        bool ext = b.fflag(o, "extensionFlag");
        if (chan == 0) {
            o.add("note", std::string("program_config_element present; channel layout not decoded"));
        } else if (!ext && !sbr && b.left() >= 16) {
            // Backward-compatible explicit SBR/PS signalling after the core config.
            uint64_t p0 = b.pos();
            if (b.u(11) == 0x2b7) {
                uint64_t extAot = b.u(5);
                if (extAot == 5 && b.flag()) {
                    sbr = true;
                    extRate = readRate(b, o, "extensionSamplingFrequency");
                    if (b.left() >= 12 && b.u(11) == 0x548) ps = b.flag();
                }
                o.add("explicit_sbr_signalling", true, {}, b.range(p0, b.pos()), "sync extension 0x2b7 after GASpecificConfig");
            }
        }
    }
    o.add("sbr_present", sbr, {}, {}, sbr ? "HE-AAC: output rate is the extension rate" : "");
    o.add("ps_present", ps);
    if (!b.ok() && rate == 0) {
        s.malformed.push_back("AudioSpecificConfig truncated");
        return;
    }
    s.profile = aotName(sbr ? (ps ? 29 : 5) : aot);
    if (rate) s.sampleRate = static_cast<uint32_t>(rate);
    if (extRate) s.extSampleRate = static_cast<uint32_t>(extRate);
    if (chan) s.channels = aacChannels(chan) ? aacChannels(chan) : std::optional<uint32_t>{};
    // PS turns a mono core into stereo output.
    if (ps && chan == 1) o.add("output_channels", uint64_t{2}, {}, {}, "parametric stereo expands the mono core");
    s.sbr = sbr;
    s.ps = ps;
    s.audioSpecificConfig = r;
}

void parseEsds(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"esds"});
    Out o(out, "esds.");
    Reader rd(src, r);
    rd.skip(4);  // version and flags
    auto readDesc = [&](uint8_t& tag, uint64_t& len) {
        tag = rd.u8();
        len = 0;
        for (int i = 0; i < 4; ++i) {
            uint8_t c = rd.u8();
            len = (len << 7) | (c & 0x7f);
            if (!(c & 0x80)) break;
        }
        return rd.ok();
    };
    uint8_t tag;
    uint64_t len;
    if (!readDesc(tag, len) || tag != 0x03) {
        s.malformed.push_back("esds does not start with an ES_Descriptor");
        return;
    }
    uint64_t esEnd = std::min(r.end(), rd.pos() + len);
    o.add("ES_ID", uint64_t{rd.u16be()}, {}, ByteRange{rd.pos() - 2, 2});
    uint8_t fl = rd.u8();
    if (fl & 0x80) rd.skip(2);
    if (fl & 0x40) rd.skip(rd.u8());
    if (fl & 0x20) rd.skip(2);
    for (int guard = 0; guard < 16 && rd.ok() && rd.pos() < esEnd; ++guard) {
        if (!readDesc(tag, len)) break;
        uint64_t start = rd.pos(), end = std::min(esEnd, start + len);
        if (tag == 0x04) {
            uint8_t oti = rd.u8();
            const char* otiName = oti == 0x40 ? "MPEG-4 Audio" : oti == 0x66 || oti == 0x67 || oti == 0x68 ? "MPEG-2 AAC"
                                  : oti == 0x69 || oti == 0x6B ? "MPEG audio (mp3)" : oti == 0xA5 ? "AC-3"
                                  : oti == 0xA6 ? "E-AC-3" : oti == 0xAD ? "Opus" : "other";
            o.add("objectTypeIndication", uint64_t{oti}, std::format("0x{:02X} ({})", oti, otiName), ByteRange{start, 1});
            uint8_t st = rd.u8();
            o.add("streamType", uint64_t(st >> 2), {}, ByteRange{start + 1, 1});
            o.add("bufferSizeDB", uint64_t{rd.u24be()}, {}, ByteRange{start + 2, 3});
            o.add("maxBitrate", uint64_t{rd.u32be()}, {}, ByteRange{start + 5, 4});
            o.add("avgBitrate", uint64_t{rd.u32be()}, {}, ByteRange{start + 9, 4}, "0 = variable bitrate");
            if (rd.pos() < end && readDesc(tag, len) && tag == 0x05) {
                ByteRange dsi{rd.pos(), std::min(len, end > rd.pos() ? end - rd.pos() : 0)};
                o.add("DecoderSpecificInfo", hexString(src.view(dsi), 16), {}, dsi);
                if (oti == 0x40 || (oti >= 0x66 && oti <= 0x68))
                    parseAudioSpecificConfig(src, dsi, Out(out, "asc."), s);
            }
        }
        rd.seek(end);
    }
    if (!rd.ok()) s.malformed.push_back("esds descriptors run past the end of the box");
}

void parseOpusConfig(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"dOps"});
    auto head = src.view(r.offset, 8);
    bool ogg = head.size() == 8 && std::string_view(reinterpret_cast<const char*>(head.data()), 8) == "OpusHead";
    Out o(out, ogg ? "OpusHead." : "dOps.");
    Reader rd(src, r);
    if (ogg) rd.skip(8);
    auto at = [&](uint64_t n) { return ByteRange{rd.pos(), n}; };
    auto rg = at(1);
    o.add("Version", uint64_t{rd.u8()}, {}, rg);
    rg = at(1);
    uint8_t ch = rd.u8();
    o.add("OutputChannelCount", uint64_t{ch}, {}, rg);
    // dOps is big-endian, OpusHead (Matroska CodecPrivate, Ogg) little-endian.
    rg = at(2);
    o.add("PreSkip", uint64_t{ogg ? rd.u16le() : rd.u16be()}, {}, rg, "samples at 48 kHz to discard at start");
    rg = at(4);
    uint32_t rate = ogg ? rd.u32le() : rd.u32be();
    o.add("InputSampleRate", uint64_t{rate}, std::format("{} Hz", rate), rg, "original input rate; Opus always decodes at 48 kHz");
    rg = at(2);
    int16_t gain = static_cast<int16_t>(ogg ? rd.u16le() : rd.u16be());
    o.add("OutputGain", int64_t{gain}, std::format("{:g} dB", gain / 256.0), rg);
    rg = at(1);
    uint8_t family = rd.u8();
    static constexpr const char* fam[] = {"0 (mono/stereo, RTP order)", "1 (Vorbis order, up to 8 channels)",
                                          "2 (ambisonics)", "3 (ambisonics with demixing)"};
    o.add("ChannelMappingFamily", uint64_t{family}, family < 4 ? fam[family] : std::format("{} (unknown)", family), rg);
    if (family != 0 && rd.ok()) {
        rg = at(1);
        o.add("StreamCount", uint64_t{rd.u8()}, {}, rg);
        rg = at(1);
        o.add("CoupledCount", uint64_t{rd.u8()}, {}, rg);
        rg = at(ch);
        auto map = rd.bytes(ch);
        if (rd.ok()) o.add("ChannelMapping", hexString(map, 255), {}, rg);
    }
    if (!rd.ok()) {
        s.malformed.push_back("Opus configuration truncated");
        return;
    }
    s.channels = ch;
    s.sampleRate = 48000;
}

void parseFlacConfig(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"dfLa"});
    Out o(out, "flac.");
    Reader rd(src, r);
    rd.skip(4);  // dfLa version/flags, or the "fLaC" marker
    for (int n = 0; n < 32 && rd.ok() && rd.remaining() >= 4; ++n) {
        uint8_t h = rd.u8();
        uint32_t len = rd.u24be();
        uint64_t start = rd.pos();
        unsigned type = h & 0x7f;
        if ((type == 0) && len >= 34 && rd.remaining() >= 34) {
            Bits b(src.view(start, 34), start, false);
            Out si = o.sub("STREAMINFO");
            b.fu(si, "min_block_size", 16);
            b.fu(si, "max_block_size", 16);
            b.fu(si, "min_frame_size", 24);
            b.fu(si, "max_frame_size", 24);
            uint64_t b0 = b.pos();
            uint64_t rate = b.u(20);
            si.add("sample_rate", rate, std::format("{} Hz", rate), b.range(b0, b.pos()));
            b0 = b.pos();
            uint64_t chans = b.u(3) + 1;
            si.add("channels", chans, {}, b.range(b0, b.pos()));
            b0 = b.pos();
            uint64_t bps = b.u(5) + 1;
            si.add("bits_per_sample", bps, {}, b.range(b0, b.pos()));
            b.fu(si, "total_samples", 36, {}, "0 = unknown");
            si.add("md5", hexString(src.view(start + 18, 16), 16), {}, ByteRange{start + 18, 16});
            s.sampleRate = static_cast<uint32_t>(rate);
            s.channels = static_cast<uint32_t>(chans);
            s.bitDepth = static_cast<int>(bps);
        } else {
            o.add(std::format("block[{}].type", n), uint64_t{type}, {}, ByteRange{start - 4, uint64_t{len} + 4});
        }
        rd.skip(len);
        if (h & 0x80) break;
    }
}

void parseDac3(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"dac3"});
    Out o(out, "dac3.");
    if (r.size < 3) return;
    Bits b(src.view(r.offset, 3), r.offset, false);
    static constexpr uint32_t rates[] = {48000, 44100, 32000, 0};
    uint64_t b0 = b.pos();
    uint64_t fscod = b.u(2);
    o.add("fscod", fscod, std::format("{} ({} Hz)", fscod, rates[fscod]), b.range(b0, b.pos()));
    b.fu(o, "bsid", 5);
    b.fu(o, "bsmod", 3);
    b0 = b.pos();
    uint64_t acmod = b.u(3);
    o.add("acmod", acmod, std::format("{} ({})", acmod, acmodName(acmod)), b.range(b0, b.pos()));
    bool lfe = b.fflag(o, "lfeon");
    b0 = b.pos();
    uint64_t brc = b.u(5);
    static constexpr uint32_t kbps[] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 576, 640};
    o.add("bit_rate_code", brc, brc < 19 ? std::format("{} ({} kbit/s)", brc, kbps[brc]) : std::format("{}", brc),
          b.range(b0, b.pos()));
    if (rates[fscod]) s.sampleRate = rates[fscod];
    s.channels = ac3Channels(acmod, lfe);
}

void parseDec3(const ByteSource& src, ByteRange whole, std::vector<Field>& out, Summary& s) {
    ByteRange r = boxPayload(src, whole, {"dec3"});
    Out o(out, "dec3.");
    if (r.size < 5) return;
    Bits b(src.view(r.offset, std::min<uint64_t>(r.size, 64)), r.offset, false);
    b.fu(o, "data_rate", 13, {}, "kbit/s");
    uint64_t nInd = b.fu(o, "num_ind_sub", 3) + 1;
    static constexpr uint32_t rates[] = {48000, 44100, 32000, 0};
    for (uint64_t i = 0; i < nInd && b.ok(); ++i) {
        Out sub = o.sub(std::format("substream[{}]", i));
        uint64_t fscod = b.fu(sub, "fscod", 2);
        b.fu(sub, "bsid", 5);
        b.skip(1);
        b.fflag(sub, "asvc");
        b.fu(sub, "bsmod", 3);
        uint64_t b0 = b.pos();
        uint64_t acmod = b.u(3);
        sub.add("acmod", acmod, std::format("{} ({})", acmod, acmodName(acmod)), b.range(b0, b.pos()));
        bool lfe = b.fflag(sub, "lfeon");
        b.skip(3);
        uint64_t dep = b.fu(sub, "num_dep_sub", 4);
        if (dep > 0) b.fu(sub, "chan_loc", 9);
        else b.skip(1);
        if (i == 0 && b.ok()) {
            if (rates[fscod & 3]) s.sampleRate = rates[fscod & 3];
            // Dependent substreams add channels whose count chan_loc encodes;
            // the independent core is what every decoder can rely on.
            s.channels = ac3Channels(acmod, lfe);
        }
    }
    if (b.ok() && b.left() >= 16) {
        b.skip(7);
        if (b.fflag(o, "flag_ec3_extension_type_a", "1 = Joint Object Coding (Dolby Atmos)"))
            b.fu(o, "complexity_index_type_a", 8);
    }
}

}  // namespace strata::codec
