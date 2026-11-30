// Second opinion from libavcodec. The in-house decoders expose structure; this
// confirms that a real decoder reads the same picture size, profile and pixel
// format from the same bytes, which catches both our bugs and files whose
// configuration record disagrees with the bitstream it describes.
#include <cstring>
#include <memory>
#include <mutex>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/log.h>
#include <libavutil/pixdesc.h>
}

#include "codec_detail.hpp"

namespace strata::codec {

namespace {

constexpr uint64_t kMaxExtradata = 1 << 20;
constexpr uint64_t kMaxSample = 32ull << 20;

AVCodecID idFor(std::string_view codec) {
    if (codec == "h264") return AV_CODEC_ID_H264;
    if (codec == "hevc") return AV_CODEC_ID_HEVC;
    if (codec == "av1") return AV_CODEC_ID_AV1;
    if (codec == "vp9") return AV_CODEC_ID_VP9;
    if (codec == "vp8") return AV_CODEC_ID_VP8;
    if (codec == "aac") return AV_CODEC_ID_AAC;
    if (codec == "opus") return AV_CODEC_ID_OPUS;
    if (codec == "flac") return AV_CODEC_ID_FLAC;
    if (codec == "ac3") return AV_CODEC_ID_AC3;
    if (codec == "eac3") return AV_CODEC_ID_EAC3;
    return AV_CODEC_ID_NONE;
}

struct CtxFree {
    void operator()(AVCodecContext* c) const { avcodec_free_context(&c); }
};
struct PktFree {
    void operator()(AVPacket* p) const { av_packet_free(&p); }
};
struct FrameFree {
    void operator()(AVFrame* f) const { av_frame_free(&f); }
};

}  // namespace

LibavResult crossCheckLibav(const ByteSource& src, const Stream& st, const Summary&, ByteRange extradata) {
    static std::once_flag quiet;
    std::call_once(quiet, [] { av_log_set_level(AV_LOG_QUIET); });

    LibavResult res;
    AVCodecID id = idFor(st.codec);
    if (id == AV_CODEC_ID_NONE) return res;
    const AVCodec* dec = avcodec_find_decoder(id);
    if (!dec) {
        res.error = "no libavcodec decoder for this codec in this build";
        return res;
    }
    std::unique_ptr<AVCodecContext, CtxFree> ctx(avcodec_alloc_context3(dec));
    if (!ctx) return res;
    ctx->thread_count = 1;
    if (extradata.size > 0 && extradata.size <= kMaxExtradata) {
        auto bytes = src.view(extradata);
        ctx->extradata = static_cast<uint8_t*>(av_mallocz(bytes.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (ctx->extradata) {
            std::memcpy(ctx->extradata, bytes.data(), bytes.size());
            ctx->extradata_size = static_cast<int>(bytes.size());
        }
    }
    if (st.sampleRate) ctx->sample_rate = static_cast<int>(*st.sampleRate);
    if (st.channels) av_channel_layout_default(&ctx->ch_layout, static_cast<int>(*st.channels));
    if (avcodec_open2(ctx.get(), dec, nullptr) < 0) {
        res.error = "libavcodec refused the codec configuration";
        return res;
    }
    res.ran = true;

    // Audio decoders learn their format from extradata on open; video needs a
    // keyframe through the decoder.
    const Stream::Sample* key = nullptr;
    for (size_t i = 0; i < st.samples.size() && i < 64; ++i)
        if (st.samples[i].key) {
            key = &st.samples[i];
            break;
        }
    if (!key && !st.samples.empty()) key = &st.samples[0];
    if (key && key->size > 0 && key->size <= kMaxSample) {
        auto data = src.view(key->offset, key->size);
        std::unique_ptr<AVPacket, PktFree> pkt(av_packet_alloc());
        std::unique_ptr<AVFrame, FrameFree> frame(av_frame_alloc());
        if (pkt && frame && data.size() == key->size && av_new_packet(pkt.get(), static_cast<int>(data.size())) == 0) {
            std::memcpy(pkt->data, data.data(), data.size());
            pkt->flags |= AV_PKT_FLAG_KEY;
            bool got = false;
            if (avcodec_send_packet(ctx.get(), pkt.get()) >= 0) {
                got = avcodec_receive_frame(ctx.get(), frame.get()) >= 0;
                if (!got && avcodec_send_packet(ctx.get(), nullptr) >= 0)
                    got = avcodec_receive_frame(ctx.get(), frame.get()) >= 0;
            }
            if (got) {
                if (ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
                    res.width = frame->width;
                    res.height = frame->height;
                    if (auto* n = av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame->format))) res.pixFmt = n;
                } else if (ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
                    res.sampleRate = frame->sample_rate;
                    res.channels = frame->ch_layout.nb_channels;
                }
            } else {
                res.error = "libavcodec could not decode the first keyframe";
            }
        }
    }
    if (!res.width && ctx->codec_type == AVMEDIA_TYPE_VIDEO && ctx->width > 0) {
        res.width = ctx->width;
        res.height = ctx->height;
    }
    if (ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
        if (!res.sampleRate && ctx->sample_rate > 0) res.sampleRate = ctx->sample_rate;
        if (!res.channels && ctx->ch_layout.nb_channels > 0) res.channels = ctx->ch_layout.nb_channels;
    }
    if (ctx->profile != AV_PROFILE_UNKNOWN) {
        res.profile = ctx->profile;
        if (const char* n = avcodec_profile_name(id, ctx->profile)) res.profileName = n;
    }
    return res;
}

}  // namespace strata::codec
