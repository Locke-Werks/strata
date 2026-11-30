#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../../codec/codec_detail.hpp"
#include "strata/bytesource.hpp"
#include "strata/pipeline.hpp"

using namespace strata;
using namespace strata::codec;

namespace {

// Builds bitstreams with known values so every decoded field has an answer.
class BitWriter {
public:
    void u(unsigned n, uint64_t v) {
        for (unsigned i = n; i-- > 0;) bit((v >> i) & 1);
    }
    void ue(uint64_t v) {
        uint64_t x = v + 1;
        unsigned len = 0;
        while ((x >> len) > 1) ++len;
        u(len, 0);
        u(len + 1, x);
    }
    void se(int64_t v) { ue(v > 0 ? static_cast<uint64_t>(2 * v - 1) : static_cast<uint64_t>(-2 * v)); }
    void trailing() {
        bit(1);
        while (n_ % 8) bit(0);
    }
    std::vector<uint8_t> bytes() const { return b_; }

private:
    void bit(uint64_t v) {
        if (n_ % 8 == 0) b_.push_back(0);
        if (v) b_.back() |= static_cast<uint8_t>(0x80 >> (n_ % 8));
        ++n_;
    }
    std::vector<uint8_t> b_;
    size_t n_ = 0;
};

// Inserts emulation prevention bytes, as an encoder does.
std::vector<uint8_t> escape(const std::vector<uint8_t>& rbsp) {
    std::vector<uint8_t> out;
    int zeros = 0;
    for (uint8_t c : rbsp) {
        if (zeros >= 2 && c <= 3) {
            out.push_back(3);
            zeros = 0;
        }
        out.push_back(c);
        zeros = c == 0 ? zeros + 1 : 0;
    }
    return out;
}

std::vector<uint8_t> nal(std::initializer_list<uint8_t> header, const std::vector<uint8_t>& rbsp) {
    std::vector<uint8_t> out(header);
    auto e = escape(rbsp);
    out.insert(out.end(), e.begin(), e.end());
    return out;
}

void put16(std::vector<uint8_t>& v, uint64_t x) {
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

const Field* get(const std::vector<Field>& f, std::string_view name) {
    for (const auto& x : f)
        if (x.name == name) return &x;
    return nullptr;
}

uint64_t num(const std::vector<Field>& f, std::string_view name) {
    const Field* x = get(f, name);
    REQUIRE(x);
    if (auto* u = std::get_if<uint64_t>(&x->value)) return *u;
    if (auto* b = std::get_if<bool>(&x->value)) return *b ? 1 : 0;
    if (auto* i = std::get_if<int64_t>(&x->value)) return static_cast<uint64_t>(*i);
    FAIL("field " << name << " is not numeric");
    return 0;
}

std::string text(const std::vector<Field>& f, std::string_view name) {
    const Field* x = get(f, name);
    REQUIRE(x);
    return x->display;
}

std::vector<uint8_t> h264Sps() {
    BitWriter w;
    w.u(8, 100);  // High
    w.u(6, 0);
    w.u(2, 0);
    w.u(8, 41);
    w.ue(0);
    w.ue(1);  // 4:2:0
    w.ue(0);
    w.ue(0);
    w.u(1, 0);
    w.u(1, 0);
    w.ue(0);
    w.ue(0);  // poc type 0
    w.ue(2);
    w.ue(4);
    w.u(1, 0);
    w.ue(119);  // 120 MBs = 1920
    w.ue(67);   // 68 MBs = 1088
    w.u(1, 1);  // frame_mbs_only
    w.u(1, 1);
    w.u(1, 1);  // cropping
    w.ue(0);
    w.ue(0);
    w.ue(0);
    w.ue(4);    // 8 luma rows off the bottom
    w.u(1, 1);  // vui
    w.u(1, 1);
    w.u(8, 1);  // SAR 1:1
    w.u(1, 0);
    w.u(1, 1);
    w.u(3, 5);
    w.u(1, 0);
    w.u(1, 1);
    w.u(8, 1);
    w.u(8, 1);
    w.u(8, 1);
    w.u(1, 0);
    w.u(1, 1);  // timing
    w.u(32, 1001);
    w.u(32, 60000);
    w.u(1, 1);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 1);  // bitstream restriction
    w.u(1, 1);
    w.ue(0);
    w.ue(0);
    w.ue(16);
    w.ue(16);
    w.ue(2);
    w.ue(4);
    w.trailing();
    return nal({0x67}, w.bytes());
}

std::vector<uint8_t> h264Pps() {
    BitWriter w;
    w.ue(0);
    w.ue(0);
    w.u(1, 1);  // CABAC
    w.u(1, 0);
    w.ue(0);
    w.ue(0);
    w.ue(0);
    w.u(1, 0);
    w.u(2, 0);
    w.se(0);
    w.se(0);
    w.se(-2);
    w.u(1, 1);
    w.u(1, 0);
    w.u(1, 0);
    w.trailing();
    return nal({0x68}, w.bytes());
}

std::vector<uint8_t> avcC() {
    auto sps = h264Sps(), pps = h264Pps();
    std::vector<uint8_t> r{1, 100, 0, 41, 0xFF, 0xE1};
    put16(r, sps.size());
    r.insert(r.end(), sps.begin(), sps.end());
    r.push_back(1);
    put16(r, pps.size());
    r.insert(r.end(), pps.begin(), pps.end());
    r.insert(r.end(), {0xFD, 0xF8, 0xF8, 0x00});
    return r;
}

std::vector<uint8_t> hevcSps() {
    BitWriter w;
    w.u(4, 0);
    w.u(3, 0);
    w.u(1, 1);
    w.u(2, 0);
    w.u(1, 0);
    w.u(5, 2);  // Main 10
    w.u(32, 0x20000000);
    w.u(1, 1);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 1);
    w.u(32, 0);
    w.u(12, 0);
    w.u(8, 153);  // Level 5.1
    w.ue(0);
    w.ue(1);
    w.ue(3840);
    w.ue(2160);
    w.u(1, 0);
    w.ue(2);  // 10-bit
    w.ue(2);
    w.ue(4);
    w.u(1, 1);
    w.ue(4);
    w.ue(2);
    w.ue(0);
    w.ue(0);
    w.ue(3);
    w.ue(0);
    w.ue(3);
    w.ue(0);
    w.ue(0);
    w.u(1, 0);
    w.u(1, 1);
    w.u(1, 1);
    w.u(1, 0);
    w.ue(0);    // no short-term RPS
    w.u(1, 0);
    w.u(1, 1);
    w.u(1, 1);
    w.u(1, 1);  // vui
    w.u(1, 1);
    w.u(8, 1);
    w.u(1, 0);
    w.u(1, 1);
    w.u(3, 5);
    w.u(1, 0);
    w.u(1, 1);
    w.u(8, 9);
    w.u(8, 16);  // PQ
    w.u(8, 9);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 1);  // timing
    w.u(32, 1001);
    w.u(32, 24000);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 0);
    w.u(1, 0);
    w.trailing();
    return nal({0x42, 0x01}, w.bytes());
}

std::vector<uint8_t> hevcSei() {
    std::vector<uint8_t> p{137, 24};
    for (uint64_t v : {13250u, 34500u, 7500u, 3000u, 34000u, 16000u, 15635u, 16450u}) put16(p, v);
    for (uint32_t v : {10000000u, 50u})
        for (int i = 3; i >= 0; --i) p.push_back(static_cast<uint8_t>(v >> (8 * i)));
    p.insert(p.end(), {144, 4});
    put16(p, 1000);
    put16(p, 400);
    p.push_back(0x80);
    return nal({0x4E, 0x01}, p);
}

std::vector<uint8_t> hvcC() {
    std::vector<uint8_t> r{1, 0x02, 0x20, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 153, 0xF0, 0, 0xFC, 0xFD, 0xFA, 0xFA, 0, 0, 0x0F, 2};
    auto sps = hevcSps(), sei = hevcSei();
    r.insert(r.end(), {0x80 | 33, 0, 1});
    put16(r, sps.size());
    r.insert(r.end(), sps.begin(), sps.end());
    r.insert(r.end(), {0x80 | 39, 0, 1});
    put16(r, sei.size());
    r.insert(r.end(), sei.begin(), sei.end());
    return r;
}

std::vector<uint8_t> heAacEsds() {
    BitWriter w;
    w.u(5, 5);
    w.u(4, 6);  // 24000
    w.u(4, 2);
    w.u(4, 3);  // 48000
    w.u(5, 2);
    w.u(3, 0);
    auto asc = w.bytes();
    REQUIRE(asc.size() == 4);
    std::vector<uint8_t> r{0, 0, 0, 0, 0x03, 27, 0, 1, 0, 0x04, 19, 0x40, 0x15, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0x80, 0, 0x05, 4};
    r.insert(r.end(), asc.begin(), asc.end());
    r.insert(r.end(), {0x06, 1, 2});
    return r;
}

struct Built {
    std::vector<uint8_t> bytes;
    std::unique_ptr<ByteSource> src;
    Analysis a;
};

std::unique_ptr<Built> single(std::vector<uint8_t> config, std::string codec, StreamKind kind) {
    auto b = std::make_unique<Built>();
    b->bytes = std::move(config);
    b->src = ByteSource::fromMemory(b->bytes);
    Stream st;
    st.index = 0;
    st.kind = kind;
    st.codec = std::move(codec);
    st.codecConfig = ByteRange{0, b->bytes.size()};
    b->a.streams.push_back(std::move(st));
    return b;
}

int countDiag(const Analysis& a, std::string_view id) {
    return static_cast<int>(std::count_if(a.diagnostics.begin(), a.diagnostics.end(), [&](auto& d) { return d.id == id; }));
}

std::vector<uint8_t> readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

uint64_t be32(const std::vector<uint8_t>& d, size_t at) {
    return (uint64_t{d[at]} << 24) | (uint64_t{d[at + 1]} << 16) | (uint64_t{d[at + 2]} << 8) | d[at + 3];
}

// Locates a box by fourcc with a plain byte search; independent of the ISO
// BMFF parser on purpose.
std::optional<ByteRange> findBox(const std::vector<uint8_t>& d, const char* fourcc) {
    auto it = std::search(d.begin(), d.end(), fourcc, fourcc + 4);
    if (it == d.end() || it - d.begin() < 4) return std::nullopt;
    size_t at = static_cast<size_t>(it - d.begin()) - 4;
    return ByteRange{at, be32(d, at)};
}

// First sample of the first track: stco[0] and stsz[0].
std::optional<Stream::Sample> firstSample(const std::vector<uint8_t>& d) {
    auto stsz = findBox(d, "stsz");
    auto stco = findBox(d, "stco");
    if (!stsz || !stco) return std::nullopt;
    uint64_t fixed = be32(d, stsz->offset + 12);
    uint64_t size = fixed ? fixed : be32(d, stsz->offset + 20);
    uint64_t off = be32(d, stco->offset + 16);
    return Stream::Sample{off, size, 0, 0, true};
}

}  // namespace

TEST_CASE("H.264 avcC, SPS and PPS decode to known values", "[codec]") {
    auto b = single(avcC(), "h264", StreamKind::Video);
    b->a.streams[0].width = 1920;
    b->a.streams[0].height = 1080;
    b->a.streams[0].frameRate = 29.97;
    enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
    const auto& f = b->a.streams[0].codecParams;

    CHECK(text(f, "profile") == "High");
    CHECK(text(f, "level") == "4.1");
    CHECK(text(f, "resolution") == "1920x1080");
    CHECK(text(f, "chroma_format") == "4:2:0");
    CHECK(num(f, "bit_depth") == 8);
    CHECK(num(f, "sps.coded_height") == 1088);
    CHECK(num(f, "sps.frame_crop_bottom_offset") == 4);
    CHECK(num(f, "sps.vui.colour_primaries") == 1);
    CHECK(num(f, "sps.vui.video_full_range_flag") == 0);
    CHECK(num(f, "sps.vui.fixed_frame_rate_flag") == 1);
    CHECK(num(f, "sps.vui.max_num_reorder_frames") == 2);
    CHECK(text(f, "sample_aspect_ratio") == "1:1");
    CHECK(text(f, "hdr_format") == "SDR");
    CHECK(num(f, "avcC.lengthSizeMinusOne") == 3);
    CHECK(num(f, "pps.entropy_coding_mode_flag") == 1);
    CHECK(text(f, "pps.entropy_coding_mode_flag") == "1 (CABAC)");
    CHECK(static_cast<int64_t>(num(f, "pps.chroma_qp_index_offset")) == -2);
    CHECK(num(f, "avcC.bit_depth_luma_minus8") == 0);

    // Field ranges land inside the SPS NAL: profile_idc is the byte after the header.
    const Field* p = get(f, "sps.profile_idc");
    REQUIRE(p->range);
    CHECK(p->range->offset == 9);
    CHECK(p->range->size == 1);

    const Field* fr = get(f, "frame_rate");
    REQUIRE(fr);
    CHECK_THAT(std::get<double>(fr->value), Catch::Matchers::WithinAbs(29.97, 0.001));
    CHECK(countDiag(b->a, "codec-metadata-mismatch") == 0);
}

TEST_CASE("Container size and rate contradicting the SPS are diagnosed", "[codec]") {
    auto b = single(avcC(), "h264", StreamKind::Video);
    b->a.streams[0].width = 1280;
    b->a.streams[0].height = 720;
    b->a.streams[0].frameRate = 25.0;
    enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
    REQUIRE(countDiag(b->a, "codec-metadata-mismatch") == 2);
    const auto& d = b->a.diagnostics[0];
    CHECK(d.stream == 0);
    CHECK(d.evidence.size() == 2);
    CHECK(d.evidence[0].find("1280x720") != std::string::npos);
    CHECK(d.evidence[1].find("1920x1080") != std::string::npos);
}

TEST_CASE("HEVC hvcC with SPS and HDR SEI decodes, emulation prevention handled", "[codec]") {
    auto bytes = hvcC();
    auto b = single(bytes, "hevc", StreamKind::Video);
    b->a.streams[0].frameRate = 23.976;
    enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
    const auto& f = b->a.streams[0].codecParams;
    CHECK(text(f, "profile") == "Main 10");
    CHECK(text(f, "level") == "5.1");
    CHECK(text(f, "tier") == "Main");
    CHECK(text(f, "resolution") == "3840x2160");
    CHECK(num(f, "bit_depth") == 10);
    CHECK(text(f, "chroma_format") == "4:2:0");
    CHECK(num(f, "sps.vui.transfer_characteristics") == 16);
    CHECK(num(f, "sps.vui.colour_primaries") == 9);
    CHECK(num(f, "hvcC.lengthSizeMinusOne") == 3);
    CHECK(num(f, "sei.mastering_display_colour_volume.max_display_mastering_luminance") == 10000000);
    CHECK(num(f, "sei.mastering_display_colour_volume.min_display_mastering_luminance") == 50);
    CHECK(num(f, "sei.content_light_level_info.max_content_light_level") == 1000);
    CHECK(num(f, "sei.content_light_level_info.max_pic_average_light_level") == 400);
    CHECK(text(f, "hdr_format") == "HDR10");
    CHECK(countDiag(b->a, "codec-metadata-mismatch") == 0);
    CHECK(countDiag(b->a, "codec-config-malformed") == 0);

    // min luminance 50 is 00 00 00 32 and needs an emulation prevention byte,
    // so its range spans five file bytes, not four.
    const Field* minL = get(f, "sei.mastering_display_colour_volume.min_display_mastering_luminance");
    REQUIRE(minL->range);
    CHECK(minL->range->size == 5);
    CHECK(b->bytes[minL->range->end() - 1] == 0x32);
}

TEST_CASE("Dolby Vision configuration passed through the tag labels the HDR format", "[codec]") {
    auto bytes = hvcC();
    size_t dvAt = bytes.size();
    std::vector<uint8_t> dv{0, 0, 0, 32, 'd', 'v', 'c', 'C', 1, 0, 0x10, 0x35, 0x10};
    dv.resize(32, 0);
    bytes.insert(bytes.end(), dv.begin(), dv.end());
    auto b = single(bytes, "hevc", StreamKind::Video);
    b->a.streams[0].codecConfig = ByteRange{0, dvAt};
    b->a.streams[0].tags["dv_config_range"] = std::format("{}:{}", dvAt, dv.size());
    enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
    const auto& f = b->a.streams[0].codecParams;
    CHECK(num(f, "dovi.dv_profile") == 8);
    CHECK(num(f, "dovi.dv_level") == 6);
    CHECK(num(f, "dovi.rpu_present_flag") == 1);
    CHECK(num(f, "dovi.el_present_flag") == 0);
    CHECK(num(f, "dovi.bl_present_flag") == 1);
    CHECK(num(f, "dovi.dv_bl_signal_compatibility_id") == 1);
    CHECK(text(f, "hdr_format") == "Dolby Vision profile 8.1 (HDR10 compatible)");
}

TEST_CASE("esds with HE-AAC AudioSpecificConfig", "[codec]") {
    auto b = single(heAacEsds(), "aac", StreamKind::Audio);
    b->a.streams[0].sampleRate = 48000;
    b->a.streams[0].channels = 2;
    enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
    const auto& f = b->a.streams[0].codecParams;
    CHECK(num(f, "esds.objectTypeIndication") == 0x40);
    CHECK(num(f, "asc.audioObjectType") == 5);
    CHECK(num(f, "asc.samplingFrequency") == 24000);
    CHECK(num(f, "asc.extensionSamplingFrequency") == 48000);
    CHECK(num(f, "asc.channelConfiguration") == 2);
    CHECK(num(f, "asc.sbr_present") == 1);
    CHECK(num(f, "sample_rate") == 48000);
    CHECK(num(f, "channels") == 2);
    CHECK(countDiag(b->a, "codec-metadata-mismatch") == 0);

    auto c = single(heAacEsds(), "aac", StreamKind::Audio);
    c->a.streams[0].sampleRate = 44100;
    c->a.streams[0].channels = 6;
    enrichCodecs(*c->src, c->a, Options{.decodeCodec = false});
    CHECK(countDiag(c->a, "codec-metadata-mismatch") == 2);
}

TEST_CASE("Raw AudioSpecificConfig as Matroska CodecPrivate", "[codec]") {
    auto b = single({0x11, 0x90}, "aac", StreamKind::Audio);  // AAC LC, 48 kHz, stereo
    enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
    const auto& f = b->a.streams[0].codecParams;
    CHECK(num(f, "asc.audioObjectType") == 2);
    CHECK(num(f, "asc.samplingFrequency") == 48000);
    CHECK(num(f, "channels") == 2);
}

TEST_CASE("Opus, FLAC, AC-3 and E-AC-3 configuration records", "[codec]") {
    {
        std::vector<uint8_t> d{0, 6, 0x01, 0x38, 0, 0, 0xBB, 0x80, 0, 0, 1, 4, 2, 0, 4, 1, 2, 3, 5};
        auto b = single(d, "opus", StreamKind::Audio);
        enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
        const auto& f = b->a.streams[0].codecParams;
        CHECK(num(f, "dOps.OutputChannelCount") == 6);
        CHECK(num(f, "dOps.PreSkip") == 312);
        CHECK(num(f, "dOps.ChannelMappingFamily") == 1);
        CHECK(num(f, "dOps.StreamCount") == 4);
        CHECK(num(f, "dOps.CoupledCount") == 2);
    }
    {
        std::vector<uint8_t> d{'f', 'L', 'a', 'C', 0x80, 0, 0, 34};
        BitWriter w;
        w.u(16, 4096);
        w.u(16, 4096);
        w.u(24, 0);
        w.u(24, 0);
        w.u(20, 44100);
        w.u(3, 1);
        w.u(5, 15);
        w.u(36, 88200);
        auto si = w.bytes();
        si.resize(34, 0);
        d.insert(d.end(), si.begin(), si.end());
        auto b = single(d, "flac", StreamKind::Audio);
        enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
        const auto& f = b->a.streams[0].codecParams;
        CHECK(num(f, "flac.STREAMINFO.sample_rate") == 44100);
        CHECK(num(f, "flac.STREAMINFO.channels") == 2);
        CHECK(num(f, "flac.STREAMINFO.bits_per_sample") == 16);
        CHECK(num(f, "flac.STREAMINFO.total_samples") == 88200);
    }
    {
        BitWriter w;
        w.u(2, 0);    // 48 kHz
        w.u(5, 8);
        w.u(3, 0);
        w.u(3, 7);    // 3/2
        w.u(1, 1);    // LFE
        w.u(5, 14);   // 384 kbit/s
        w.u(5, 0);
        auto b = single(w.bytes(), "ac3", StreamKind::Audio);
        b->a.streams[0].channels = 6;
        enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
        const auto& f = b->a.streams[0].codecParams;
        CHECK(num(f, "channels") == 6);
        CHECK(num(f, "sample_rate") == 48000);
        CHECK(text(f, "dac3.bit_rate_code") == "14 (384 kbit/s)");
        CHECK(countDiag(b->a, "codec-metadata-mismatch") == 0);
    }
    {
        BitWriter w;
        w.u(13, 768);
        w.u(3, 0);
        w.u(2, 0);
        w.u(5, 16);
        w.u(1, 0);
        w.u(1, 0);
        w.u(3, 0);
        w.u(3, 7);
        w.u(1, 1);
        w.u(3, 0);
        w.u(4, 0);
        w.u(1, 0);
        w.u(7, 0);
        w.u(1, 1);   // JOC
        w.u(8, 16);
        auto b = single(w.bytes(), "eac3", StreamKind::Audio);
        enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
        const auto& f = b->a.streams[0].codecParams;
        CHECK(num(f, "dec3.data_rate") == 768);
        CHECK(num(f, "dec3.flag_ec3_extension_type_a") == 1);
        CHECK(num(f, "dec3.complexity_index_type_a") == 16);
    }
}

TEST_CASE("AV1 av1C with sequence header and vpcC", "[codec]") {
    {
        BitWriter w;
        w.u(3, 0);    // Main
        w.u(1, 0);
        w.u(1, 0);
        w.u(1, 0);    // no timing info
        w.u(1, 0);
        w.u(5, 0);    // one operating point
        w.u(12, 0);
        w.u(5, 8);    // level 4.0
        w.u(1, 0);
        w.u(4, 11);
        w.u(4, 10);
        w.u(12, 1919);
        w.u(11, 1079);
        w.u(1, 0);    // frame ids
        w.u(3, 0);
        w.u(4, 0);
        w.u(1, 0);    // order hint off
        w.u(1, 1);    // choose screen content tools
        w.u(1, 1);    // choose integer mv
        w.u(3, 0);
        w.u(1, 1);    // high bitdepth
        w.u(1, 0);    // mono
        w.u(1, 1);
        w.u(8, 9);
        w.u(8, 18);   // HLG
        w.u(8, 9);
        w.u(1, 0);
        w.u(2, 0);
        w.u(1, 0);
        w.u(1, 0);
        w.trailing();
        auto seq = w.bytes();
        std::vector<uint8_t> r{0x81, 0x08, 0x4C, 0x00, 0x0A, static_cast<uint8_t>(seq.size())};
        r.insert(r.end(), seq.begin(), seq.end());
        auto b = single(r, "av1", StreamKind::Video);
        enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
        const auto& f = b->a.streams[0].codecParams;
        CHECK(text(f, "profile") == "Main");
        CHECK(text(f, "level") == "4.0");
        CHECK(text(f, "resolution") == "1920x1080");
        CHECK(num(f, "bit_depth") == 10);
        CHECK(text(f, "chroma_format") == "4:2:0");
        CHECK(text(f, "hdr_format") == "HLG");
    }
    {
        std::vector<uint8_t> r{1, 0, 0, 0, 2, 41, 0xA2, 9, 16, 9, 0, 0};
        auto b = single(r, "vp9", StreamKind::Video);
        b->a.streams[0].codecTag = "vp09";
        enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
        const auto& f = b->a.streams[0].codecParams;
        CHECK(num(f, "vpcC.profile") == 2);
        CHECK(num(f, "vpcC.bitDepth") == 10);
        CHECK(text(f, "chroma_format") == "4:2:0");
        CHECK(text(f, "hdr_format") == "HDR10");
    }
}

TEST_CASE("colr, mdcv and clli boxes via tags", "[codec]") {
    auto bytes = avcC();
    size_t at = bytes.size();
    std::vector<uint8_t> colr{0, 0, 0, 19, 'c', 'o', 'l', 'r', 'n', 'c', 'l', 'x', 0, 9, 0, 16, 0, 9, 0x80};
    bytes.insert(bytes.end(), colr.begin(), colr.end());
    auto b = single(bytes, "h264", StreamKind::Video);
    b->a.streams[0].codecConfig = ByteRange{0, at};
    b->a.streams[0].tags["colr_range"] = std::format("{}:{}", at, colr.size());
    enrichCodecs(*b->src, b->a, Options{.decodeCodec = false});
    const auto& f = b->a.streams[0].codecParams;
    CHECK(num(f, "colr.transfer_characteristics") == 16);
    CHECK(num(f, "colr.full_range_flag") == 1);
    // The SPS says BT.709 SDR; the colr box says PQ.
    CHECK(countDiag(b->a, "codec-metadata-mismatch") == 1);
}

TEST_CASE("Garbage configuration never crashes", "[codec]") {
    uint32_t seed = 12345;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<uint8_t>(seed >> 24);
    };
    const char* codecs[] = {"h264", "hevc", "av1", "vp9", "aac", "opus", "flac", "ac3", "eac3"};
    for (int iter = 0; iter < 300; ++iter) {
        std::vector<uint8_t> d(static_cast<size_t>(rnd()) % 200);
        for (auto& c : d) c = rnd();
        if (iter % 3 == 0 && d.size() > 6) {
            d[0] = 1;  // plausible record header so decoding goes deeper
            d[5] = 0xE1;
        }
        for (const char* c : codecs) {
            auto b = single(d, c, StreamKind::Video);
            b->a.streams[0].tags["dv_config_range"] = "0:" + std::to_string(d.size());
            b->a.streams[0].tags["colr_range"] = "garbage";
            enrichCodecs(*b->src, b->a, Options{.decodeCodec = iter % 10 == 0});
        }
    }
    // A record claiming 31 SPS of 65535 bytes each in a 10-byte buffer.
    auto b = single({1, 100, 0, 41, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0}, "h264", StreamKind::Video);
    enrichCodecs(*b->src, b->a, Options{});
    CHECK(countDiag(b->a, "codec-config-malformed") >= 1);
}

TEST_CASE("Fixture avcC and esds from faststart.mp4, cross-checked by libav", "[codec]") {
    std::string path = STRATA_FIXTURES "/media/faststart.mp4";
    auto data = readFile(path);
    REQUIRE(!data.empty());
    auto avc = findBox(data, "avcC");
    auto esds = findBox(data, "esds");
    REQUIRE(avc);
    REQUIRE(esds);
    auto src = ByteSource::openFile(path);
    Analysis a;
    Stream v;
    v.index = 0;
    v.kind = StreamKind::Video;
    v.codec = "h264";
    v.width = 64;
    v.height = 64;
    v.frameRate = 25.0;
    v.codecConfig = avc;
    if (auto s = firstSample(data)) v.samples.push_back(*s);
    Stream au;
    au.index = 1;
    au.kind = StreamKind::Audio;
    au.codec = "aac";
    au.sampleRate = 48000;
    au.channels = 1;
    au.codecConfig = esds;
    a.streams.push_back(std::move(v));
    a.streams.push_back(std::move(au));
    enrichCodecs(*src, a, Options{});

    const auto& f = a.streams[0].codecParams;
    CHECK(text(f, "profile") == "Constrained Baseline");
    CHECK(text(f, "level") == "1.0");
    CHECK(text(f, "resolution") == "64x64");
    CHECK(text(f, "chroma_format") == "4:2:0");
    CHECK(text(f, "libav.resolution") == "64x64");
    CHECK(text(f, "libav.pix_fmt") == "yuv420p");
    const auto& g = a.streams[1].codecParams;
    CHECK(num(g, "asc.audioObjectType") == 2);
    CHECK(num(g, "sample_rate") == 48000);
    CHECK(num(g, "channels") == 1);
    CHECK(num(g, "libav.sample_rate") == 48000);
    CHECK(countDiag(a, "codec-metadata-mismatch") == 0);
    CHECK(countDiag(a, "codec-config-malformed") == 0);
}

TEST_CASE("Fixture hvcC from hevc.mp4, cross-checked by libav", "[codec]") {
    std::string path = STRATA_FIXTURES "/media/hevc.mp4";
    auto data = readFile(path);
    auto hv = findBox(data, "hvcC");
    REQUIRE(hv);
    auto src = ByteSource::openFile(path);
    Analysis a;
    Stream v;
    v.index = 0;
    v.kind = StreamKind::Video;
    v.codec = "hevc";
    v.width = 64;
    v.height = 64;
    v.codecConfig = hv;
    if (auto s = firstSample(data)) v.samples.push_back(*s);
    a.streams.push_back(std::move(v));
    enrichCodecs(*src, a, Options{});
    const auto& f = a.streams[0].codecParams;
    CHECK(text(f, "profile") == "Main");
    CHECK(text(f, "resolution") == "64x64");
    CHECK(num(f, "bit_depth") == 8);
    CHECK(text(f, "chroma_format") == "4:2:0");
    CHECK(text(f, "hdr_format") == "SDR");
    CHECK(get(f, "vps.vps_max_sub_layers_minus1") != nullptr);
    CHECK(get(f, "pps.pps_pic_parameter_set_id") != nullptr);
    CHECK(text(f, "libav.resolution") == "64x64");
    CHECK(countDiag(a, "codec-metadata-mismatch") == 0);
    CHECK(countDiag(a, "codec-config-malformed") == 0);
}
