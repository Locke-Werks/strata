// Codec bridge internals: in-house bitstream decoders for codec configuration
// records, plus the libav cross-check. Shared by the codec module and its
// tests only; nothing outside codec/ and tests/codec/ includes this.
//
// Inputs from container parsers
// -----------------------------
// Stream::codecConfig points at the codec configuration record. Either the
// whole box (header included) or just its payload is accepted: a leading box
// header whose fourcc matches the expected record is skipped. Matroska
// CodecPrivate is passed as-is (AVC and HEVC records are identical to the MP4
// ones; AAC is a raw AudioSpecificConfig; Opus is OpusHead; FLAC is "fLaC"
// followed by metadata blocks).
//
// Configuration that lives in its own box rather than in codecConfig is passed
// through Stream::tags as "offset:size" in decimal bytes, box header optional:
//   tags["dv_config_range"]  dvcC / dvvC / dvwC (Dolby Vision configuration),
//                            or a Matroska BlockAddIDExtraData holding the same
//   tags["colr_range"]       ISO BMFF colr (nclx, nclc, ICC)
//   tags["mdcv_range"]       ISO BMFF mdcv (mastering display colour volume)
//   tags["clli_range"]       ISO BMFF clli (content light level)
// When the stream has a node, descendants named dvcC, dvvC, dvwC, colr, mdcv
// and clli are found without a tag (already-expanded nodes only).
#pragma once

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "strata/bytesource.hpp"
#include "strata/model.hpp"

namespace strata::codec {

// What the decoders learned, in a form the cross-checks and the HDR label can
// use without re-reading fields by name.
struct Summary {
    std::string profile, level, tier;
    std::optional<uint32_t> width, height;          // display size after cropping
    std::optional<uint32_t> codedWidth, codedHeight;
    std::optional<uint32_t> sarNum, sarDen;
    std::optional<double> frameRate;                // only when the bitstream states it as fixed
    std::optional<int> bitDepth, bitDepthChroma;
    std::string chromaFormat;                       // "4:2:0", "4:0:0"...
    std::optional<int> primaries, transfer, matrix;
    std::optional<bool> fullRange;
    std::optional<int> altTransfer;                 // HEVC alternative_transfer_characteristics SEI
    bool hasMasteringDisplay = false, hasContentLight = false, hdr10plus = false;
    std::optional<int> dvProfile, dvLevel, dvCompat;
    int nalLengthSize = 4;
    // Audio.
    std::optional<uint32_t> sampleRate, channels;
    std::optional<uint32_t> extSampleRate;          // SBR output rate
    bool sbr = false, ps = false;
    std::optional<ByteRange> audioSpecificConfig;   // inside esds, for libav extradata
    std::vector<std::string> malformed;             // human notes on damaged records
};

// Appends fields under a dotted prefix ("sps.", "avcC.").
class Out {
public:
    Out(std::vector<Field>& f, std::string prefix) : f_(&f), prefix_(std::move(prefix)) {}
    Field& add(std::string_view name, FieldValue v, std::string display = {},
               std::optional<ByteRange> r = {}, std::string note = {});
    [[nodiscard]] Out sub(std::string_view p) const { return Out(*f_, prefix_ + std::string(p) + "."); }
    [[nodiscard]] std::vector<Field>& fields() const { return *f_; }

private:
    std::vector<Field>* f_;
    std::string prefix_;
};

// Bit cursor over a NAL / OBU / record that remembers where each bit came
// from in the file, so a field read at bit granularity still gets the byte
// range of the bytes it occupies, emulation prevention bytes accounted for.
class Bits {
public:
    Bits(std::span<const uint8_t> raw, uint64_t baseOffset, bool unescape);
    Bits(const Bits&) = delete;
    Bits& operator=(const Bits&) = delete;

    uint64_t u(unsigned n) { return br_.bits(n); }
    bool flag() { return br_.flag(); }
    uint64_t ue() { return br_.ue(); }
    int64_t se() { return br_.se(); }
    void skip(uint64_t n) { br_.skip(n); }
    void byteAlign() { br_.byteAlign(); }
    [[nodiscard]] uint64_t pos() const { return br_.pos(); }
    [[nodiscard]] uint64_t left() const { return br_.left(); }
    [[nodiscard]] bool ok() const { return br_.ok() && br_.pos() <= buf_.size() * 8; }
    [[nodiscard]] size_t size() const { return buf_.size(); }
    [[nodiscard]] std::optional<ByteRange> range(uint64_t bitBegin, uint64_t bitEnd) const;
    [[nodiscard]] bool moreRbspData() const;
    [[nodiscard]] std::span<const uint8_t> data() const {
        return {reinterpret_cast<const uint8_t*>(buf_.data()), buf_.size()};
    }

    // Read and record. Display defaults to the numeric value.
    uint64_t fu(Out& o, std::string_view name, unsigned n, std::string display = {}, std::string note = {});
    bool fflag(Out& o, std::string_view name, std::string note = {});
    uint64_t fue(Out& o, std::string_view name, std::string display = {}, std::string note = {});
    int64_t fse(Out& o, std::string_view name, std::string note = {});

private:
    std::span<const uint8_t> prepare(std::span<const uint8_t> raw, uint64_t base, bool unescape);
    std::string buf_;
    std::vector<uint64_t> map_;  // file offset of each byte in buf_
    BitReader br_;
};

// Skips a leading box header when it names one of `types` and its size fits.
ByteRange boxPayload(const ByteSource& src, ByteRange r, std::initializer_list<std::string_view> types);
// "offset:size" -> range, or nullopt when malformed.
std::optional<ByteRange> parseRangeTag(std::string_view s);

const char* primariesName(uint64_t v);
const char* transferName(uint64_t v);
const char* matrixName(uint64_t v);
std::string chromaName(uint64_t chromaFormatIdc);

// The opening of H.264 and HEVC VUI is identical: aspect ratio, overscan,
// video signal type with colour description, chroma sample location.
void parseVuiCommon(Bits& b, Out& o, Summary& s, bool primary);
// The HEVC profile_tier_level general part, shared by VPS and SPS.
void parseHevcPtl(Bits& b, Out& o, Summary* s, unsigned maxSubLayersMinus1);
std::string hevcProfileName(uint64_t idc);

// Video. NAL decoders take the whole NAL unit, header included.
void parseAvcC(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseH264Sps(const ByteSource& src, ByteRange nal, Out o, Summary& s, bool primary);
void parseH264Pps(const ByteSource& src, ByteRange nal, Out o);
void parseHvcC(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseHevcVps(const ByteSource& src, ByteRange nal, Out o);
void parseHevcSps(const ByteSource& src, ByteRange nal, Out o, Summary& s, bool primary);
void parseHevcPps(const ByteSource& src, ByteRange nal, Out o);
void parseHevcSei(const ByteSource& src, ByteRange nal, Out o, Summary& s);
void parseAv1C(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseAv1SequenceHeader(std::span<const uint8_t> obuPayload, uint64_t base, Out o, Summary& s);
void parseVpcC(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseDoviConfig(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseColr(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseMdcv(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseClli(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
// Scans the NAL units of one length-prefixed sample for SEI (HDR10+, mastering
// display, light level) that is not in the configuration record.
void scanSampleSei(const ByteSource& src, ByteRange sample, bool hevc, std::vector<Field>& out, Summary& s);

// Audio.
void parseEsds(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseAudioSpecificConfig(const ByteSource& src, ByteRange r, Out o, Summary& s);
void parseOpusConfig(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);  // dOps or OpusHead
void parseFlacConfig(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);  // dfLa or fLaC
void parseDac3(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);
void parseDec3(const ByteSource& src, ByteRange r, std::vector<Field>& out, Summary& s);

// "SDR", "HDR10", "HLG", "Dolby Vision profile 8.1 (HDR10 compatible)", "HDR10+".
std::string hdrFormat(const Summary& s);

// libav cross-check: what libavcodec makes of the extradata and first keyframe.
struct LibavResult {
    bool ran = false;
    std::optional<int> width, height, profile;
    std::string pixFmt, profileName;
    std::optional<int> sampleRate, channels;
    std::string error;
};
LibavResult crossCheckLibav(const ByteSource& src, const Stream& st, const Summary& s, ByteRange extradata);

}  // namespace strata::codec
