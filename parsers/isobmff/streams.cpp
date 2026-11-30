// Turns the parsed box tree into streams, sample indexes, tags and the
// file-level summary.
#include <algorithm>
#include <format>
#include <map>
#include <unordered_map>

#include "internal.hpp"

namespace strata::isobmff {

namespace {

// Sample indexes beyond this are skipped: an hour of 48 kHz PCM stored one
// sample per entry would otherwise cost gigabytes for little insight.
constexpr uint64_t kMaxSamples = 20'000'000;

Reader payloadReader(const ByteSource& src, const Node& n) {
    return Reader(src, n.range.offset + n.headerSize, n.range.end());
}

const Node* child(const Node* n, std::string_view name) { return n ? n->findChild(name) : nullptr; }

// Children of a possibly lazy node, expanding it first.
const std::vector<std::unique_ptr<Node>>& kids(const Node* n) {
    const_cast<Node*>(n)->ensureExpanded();
    return n->children;
}

const Node* path(const Node* n, std::initializer_list<std::string_view> names) {
    for (auto nm : names) n = child(n, nm);
    return n;
}

std::string codecFor(std::string_view tag) {
    static const std::unordered_map<std::string_view, const char*> k = {
        {"avc1", "h264"}, {"avc2", "h264"}, {"avc3", "h264"}, {"avc4", "h264"}, {"dva1", "h264"}, {"dvav", "h264"},
        {"hvc1", "hevc"}, {"hev1", "hevc"}, {"dvh1", "hevc"}, {"dvhe", "hevc"}, {"vvc1", "vvc"}, {"vvi1", "vvc"},
        {"av01", "av1"}, {"vp08", "vp8"}, {"vp09", "vp9"}, {"mp4v", "mpeg4"}, {"mp2v", "mpeg2video"},
        {"jpeg", "mjpeg"}, {"mjpa", "mjpeg"}, {"mjpb", "mjpegb"}, {"apch", "prores"}, {"apcn", "prores"},
        {"apcs", "prores"}, {"apco", "prores"}, {"ap4h", "prores"}, {"ap4x", "prores"}, {"s263", "h263"},
        {"h263", "h263"}, {"png ", "png"}, {"v210", "v210"}, {"2vuy", "rawvideo"}, {"raw ", "rawvideo"},
        {"mp4a", "aac"}, {"ac-3", "ac3"}, {"ec-3", "eac3"}, {"ac-4", "ac4"}, {"Opus", "opus"}, {"fLaC", "flac"},
        {"alac", "alac"}, {"samr", "amr_nb"}, {"sawb", "amr_wb"}, {"sowt", "pcm_s16le"}, {"twos", "pcm_s16be"},
        {"in24", "pcm_s24be"}, {"in32", "pcm_s32be"}, {"fl32", "pcm_f32be"}, {"fl64", "pcm_f64be"},
        {"ipcm", "pcm"}, {"fpcm", "pcm_float"}, {"lpcm", "pcm"}, {"ulaw", "pcm_mulaw"}, {"alaw", "pcm_alaw"},
        {".mp3", "mp3"}, {"mha1", "mpegh_3d_audio"}, {"mhm1", "mpegh_3d_audio"}, {"dtsc", "dts"},
        {"dtsh", "dts"}, {"dtsl", "dts"}, {"dtse", "dts"}, {"mlpa", "truehd"}, {"tx3g", "mov_text"},
        {"text", "text"}, {"wvtt", "webvtt"}, {"stpp", "ttml"}, {"c608", "eia_608"}, {"c708", "eia_708"},
        {"tmcd", "timecode"}, {"mett", "text_metadata"}, {"metx", "xml_metadata"}, {"mebx", "boxed_metadata"},
        {"rtp ", "rtp_hint"},
    };
    if (auto it = k.find(tag); it != k.end()) return it->second;
    return std::string(tag);
}

StreamKind kindFor(std::string_view h) {
    if (h == "vide" || h == "pict" || h == "auxv") return StreamKind::Video;
    if (h == "soun") return StreamKind::Audio;
    if (h == "subt" || h == "sbtl" || h == "text" || h == "clcp") return StreamKind::Subtitle;
    if (h == "tmcd") return StreamKind::Timecode;
    if (h == "meta" || h == "mdta") return StreamKind::Metadata;
    if (h == "hint") return StreamKind::Data;
    return StreamKind::Unknown;
}

std::string tagKey(const std::string& k) {
    static const std::map<std::string, std::string> m = {
        {"\xC2\xA9nam", "title"},     {"\xC2\xA9" "ART", "artist"}, {"\xC2\xA9" "alb", "album"},
        {"aART", "album_artist"},     {"\xC2\xA9" "day", "date"},   {"\xC2\xA9too", "encoder"},
        {"\xC2\xA9" "cmt", "comment"}, {"\xC2\xA9gen", "genre"},     {"gnre", "genre"},
        {"\xC2\xA9wrt", "composer"},  {"\xC2\xA9lyr", "lyrics"},    {"trkn", "track"},
        {"disk", "disc"},             {"cprt", "copyright"},        {"\xC2\xA9" "cpy", "copyright"},
        {"desc", "description"},      {"ldes", "long_description"}, {"tvsh", "show"},
        {"\xC2\xA9grp", "grouping"},  {"covr", "cover"},            {"\xC2\xA9" "des", "description"},
        {"\xC2\xA9inf", "information"}, {"\xC2\xA9swr", "encoder"}, {"\xC2\xA9xyz", "location"},
        {"\xC2\xA9" "fmt", "format"},
    };
    if (auto it = m.find(k); it != m.end()) return it->second;
    return k;
}

// Collects iTunes / QuickTime metadata under a udta or meta node.
void collectTags(const ByteSource& src, const Node* holder, std::map<std::string, std::string>& out) {
    if (!holder) return;
    for (const auto& c : kids(holder)) {
        const Node& n = *c;
        if (n.name == "meta") {
            const Node* keys = n.findChild("keys");
            if (const Node* ilst = n.findChild("ilst")) {
                for (const auto& it : kids(ilst)) {
                    std::string key = it->name;
                    if (keys) {
                        // mdta items are named by 1-based index into 'keys'
                        Reader r(src, it->range.offset + 4, it->range.offset + 8);
                        auto idx = r.u32be();
                        auto k = fieldStr(keys, std::format("key[{}]", idx));
                        if (!k.empty()) key = k;
                    }
                    if (it->name == "----") {
                        auto nm = fieldStr(it->findChild("name"), "value");
                        if (!nm.empty()) key = nm;
                    }
                    const Node* d = it->findChild("data");
                    if (!d) continue;
                    auto v = fieldStr(d, "value");
                    if (v.empty()) continue;
                    out[tagKey(key)] = v;
                }
            }
        } else if (n.name.starts_with("\xC2\xA9")) {
            auto v = fieldStr(&n, "value");
            if (!v.empty()) out[tagKey(n.name)] = v;
        }
    }
}

struct Trak {
    Stream s;
    const Node* stbl = nullptr;
    const Node* trak = nullptr;
    int64_t lastDts = 0;
    uint64_t fragDuration = 0;
    bool fragmented = false;
};

void readStartFromEdits(const ByteSource& src, const Node* elst, uint64_t movieTs, Stream& s) {
    if (!elst || !movieTs) return;
    Reader r = payloadReader(src, *elst);
    auto ver = r.u8();
    r.skip(3);
    auto count = r.u32be();
    double empty = 0;
    for (uint32_t i = 0; i < count && i < 1024 && r.ok(); ++i) {
        uint64_t dur = ver == 1 ? r.u64be() : r.u32be();
        int64_t mt = ver == 1 ? r.s64be() : int64_t(r.s32be());
        r.skip(4);
        if (!r.ok()) return;
        if (mt == -1) empty += double(dur) / double(movieTs);
        else break;
    }
    s.startSec = empty;
}

void buildTableSamples(Ctx& c, Trak& t, const Options& opt) {
    const ByteSource& src = *c.src;
    const Node* stbl = t.stbl;
    if (!stbl) return;
    Stream& s = t.s;

    // Chunk offsets are checked even without a frame index: they are cheap and
    // an offset past EOF means media the file claims but does not hold.
    std::vector<uint64_t> chunks;
    const Node* co = stbl->findChild("stco");
    bool co64 = false;
    if (!co) {
        co = stbl->findChild("co64");
        co64 = true;
    }
    if (co) {
        Reader r = payloadReader(src, *co);
        r.skip(4);
        uint64_t n = r.u32be();
        n = std::min<uint64_t>(n, r.remaining() / (co64 ? 8 : 4));
        chunks.reserve(size_t(n));
        uint64_t beyond = 0, first = 0;
        for (uint64_t i = 0; i < n; ++i) {
            uint64_t v = co64 ? r.u64be() : r.u32be();
            if (v >= src.size()) {
                if (!beyond) first = v;
                ++beyond;
            }
            chunks.push_back(v);
        }
        if (beyond)
            addDiag(c, const_cast<Node*>(co), "chunk-offset-beyond-eof", Severity::Error,
                    std::format("Track {} points at media past the end of the file", s.id),
                    "Chunk offsets locate the track's media inside the file. Offsets beyond its end mean the file "
                    "was cut short or rewritten without updating the index; those samples cannot be played.",
                    {std::format("{} of {} chunk offsets >= file size {}, first {}", beyond, n, src.size(), first)},
                    int(s.index));
    }

    // Sample sizes.
    std::vector<uint32_t> sizes;
    uint64_t constSize = 0, count = 0;
    if (const Node* z = stbl->findChild("stsz")) {
        Reader r = payloadReader(src, *z);
        r.skip(4);
        constSize = r.u32be();
        count = r.u32be();
        if (!constSize && opt.frameIndex && count <= kMaxSamples) {
            uint64_t n = std::min<uint64_t>(count, r.remaining() / 4);
            sizes.reserve(size_t(n));
            for (uint64_t i = 0; i < n; ++i) sizes.push_back(r.u32be());
            count = n;
        }
    } else if (const Node* z2 = stbl->findChild("stz2")) {
        Reader r = payloadReader(src, *z2);
        r.skip(7);
        unsigned fs = r.u8();
        count = r.u32be();
        if ((fs == 4 || fs == 8 || fs == 16) && opt.frameIndex && count <= kMaxSamples) {
            uint64_t n = std::min<uint64_t>(count, r.remaining() * 8 / fs);
            sizes.reserve(size_t(n));
            uint8_t cur = 0;
            for (uint64_t i = 0; i < n; ++i) {
                if (fs == 16) sizes.push_back(r.u16be());
                else if (fs == 8) sizes.push_back(r.u8());
                else {
                    if (i % 2 == 0) cur = r.u8();
                    sizes.push_back(i % 2 == 0 ? cur >> 4 : cur & 0xf);
                }
            }
            count = n;
        }
    }
    s.sampleCount = count;
    if (!opt.frameIndex || count == 0 || count > kMaxSamples) return;
    if (!constSize && sizes.size() < count) count = sizes.size();

    struct Stsc { uint32_t first, spc; };
    std::vector<Stsc> stsc;
    if (const Node* n = stbl->findChild("stsc")) {
        Reader r = payloadReader(src, *n);
        r.skip(4);
        uint64_t k = std::min<uint64_t>(r.u32be(), r.remaining() / 12);
        for (uint64_t i = 0; i < k; ++i) {
            Stsc e{r.u32be(), r.u32be()};
            r.skip(4);
            stsc.push_back(e);
        }
    }
    std::vector<std::pair<uint32_t, uint32_t>> stts, ctts;
    auto readPairs = [&](const char* nm, auto& v) {
        if (const Node* n = stbl->findChild(nm)) {
            Reader r = payloadReader(src, *n);
            r.skip(4);
            uint64_t k = std::min<uint64_t>(r.u32be(), r.remaining() / 8);
            for (uint64_t i = 0; i < k; ++i) {
                auto a = r.u32be();
                auto b = r.u32be();
                v.emplace_back(a, b);
            }
        }
    };
    readPairs("stts", stts);
    readPairs("ctts", ctts);
    std::vector<uint32_t> sync;
    bool allSync = true;
    if (const Node* n = stbl->findChild("stss")) {
        allSync = false;
        Reader r = payloadReader(src, *n);
        r.skip(4);
        uint64_t k = std::min<uint64_t>(r.u32be(), r.remaining() / 4);
        for (uint64_t i = 0; i < k; ++i) sync.push_back(r.u32be());
        std::sort(sync.begin(), sync.end());
    }

    s.samples.reserve(size_t(count));
    // Offsets: walk chunks, assigning samples_per_chunk from stsc.
    std::vector<uint64_t> offsets;
    offsets.reserve(size_t(count));
    size_t si = 0;
    for (size_t ci = 0; ci < chunks.size() && offsets.size() < count; ++ci) {
        uint32_t chunkNo = uint32_t(ci + 1);
        while (si + 1 < stsc.size() && stsc[si + 1].first <= chunkNo) ++si;
        uint64_t spc = stsc.empty() ? 0 : stsc[si].spc;
        uint64_t off = chunks[ci];
        for (uint64_t k = 0; k < spc && offsets.size() < count; ++k) {
            offsets.push_back(off);
            off += constSize ? constSize : sizes[offsets.size() - 1];
        }
    }
    size_t tsI = 0, ctI = 0;
    uint32_t tsLeft = stts.empty() ? 0 : stts[0].first, ctLeft = ctts.empty() ? 0 : ctts[0].first;
    int64_t dts = 0;
    size_t syncI = 0;
    for (uint64_t i = 0; i < count; ++i) {
        while (tsLeft == 0 && tsI + 1 < stts.size()) tsLeft = stts[++tsI].first;
        while (ctLeft == 0 && ctI + 1 < ctts.size()) ctLeft = ctts[++ctI].first;
        int64_t delta = stts.empty() ? 0 : stts[tsI].second;
        int64_t cto = ctts.empty() || ctLeft == 0 ? 0 : int64_t(int32_t(ctts[ctI].second));
        bool key = allSync;
        if (!allSync) {
            while (syncI < sync.size() && sync[syncI] < i + 1) ++syncI;
            key = syncI < sync.size() && sync[syncI] == i + 1;
        }
        Stream::Sample sm{i < offsets.size() ? offsets[i] : 0, constSize ? constSize : sizes[i], dts, dts + cto, key};
        s.samples.push_back(sm);
        dts += delta;
        if (tsLeft) --tsLeft;
        if (ctLeft) --ctLeft;
    }
    t.lastDts = dts;
}

void buildFragmentSamples(Ctx& c, Analysis& a, std::vector<Trak>& traks, const Options& opt) {
    const ByteSource& src = *c.src;
    std::unordered_map<uint64_t, size_t> byId;
    for (size_t i = 0; i < traks.size(); ++i) byId[traks[i].s.id] = i;
    struct Trex { uint32_t dur = 0, size = 0, flags = 0; };
    std::unordered_map<uint64_t, Trex> trex;
    if (const Node* mvex = path(a.root.get(), {"moov", "mvex"}))
        for (const auto& ch : kids(mvex))
            if (ch->name == "trex")
                trex[fieldU(ch.get(), "track_ID")] = {uint32_t(fieldU(ch.get(), "default_sample_duration")),
                                                     uint32_t(fieldU(ch.get(), "default_sample_size")),
                                                     uint32_t(fieldU(ch.get(), "default_sample_flags"))};

    for (const auto& top : a.root->children) {
        if (top->name != "moof") continue;
        const Node& moof = *top;
        uint64_t prevEnd = moof.range.offset;
        bool firstTraf = true;
        for (const auto& tc : kids(&moof)) {
            if (tc->name != "traf") continue;
            const Node* tfhd = tc->findChild("tfhd");
            if (!tfhd) continue;
            uint64_t tid = fieldU(tfhd, "track_ID");
            auto it = byId.find(tid);
            if (it == byId.end()) continue;
            Trak& t = traks[it->second];
            t.fragmented = true;
            uint32_t hf = uint32_t(fieldU(tfhd, "flags"));
            Trex d = trex[tid];
            uint64_t base = (hf & 1) ? fieldU(tfhd, "base_data_offset")
                            : ((hf & 0x20000) || firstTraf) ? moof.range.offset
                                                            : prevEnd;
            firstTraf = false;
            uint32_t defDur = (hf & 8) ? uint32_t(fieldU(tfhd, "default_sample_duration")) : d.dur;
            uint32_t defSize = (hf & 0x10) ? uint32_t(fieldU(tfhd, "default_sample_size")) : d.size;
            uint32_t defFlags = (hf & 0x20) ? uint32_t(fieldU(tfhd, "default_sample_flags")) : d.flags;
            int64_t dts = t.lastDts;
            if (const Node* tfdt = tc->findChild("tfdt")) dts = int64_t(fieldU(tfdt, "baseMediaDecodeTime"));
            uint64_t cursor = base;
            for (const auto& rc : kids(tc.get())) {
                if (rc->name != "trun") continue;
                Reader r = payloadReader(src, *rc);
                auto ver = r.u8();
                uint32_t fl = r.u24be();
                uint32_t n = r.u32be();
                if (fl & 1) cursor = uint64_t(int64_t(base) + r.s32be());
                uint32_t firstFlags = (fl & 4) ? r.u32be() : defFlags;
                bool hasFirst = fl & 4;
                for (uint32_t i = 0; i < n && r.ok(); ++i) {
                    uint32_t dur = (fl & 0x100) ? r.u32be() : defDur;
                    uint32_t sz = (fl & 0x200) ? r.u32be() : defSize;
                    uint32_t sf = (fl & 0x400) ? r.u32be() : (i == 0 && hasFirst ? firstFlags : defFlags);
                    int64_t cto = 0;
                    if (fl & 0x800) cto = ver ? int64_t(r.s32be()) : int64_t(r.u32be());
                    if (!r.ok()) break;
                    if (opt.frameIndex && t.s.samples.size() < kMaxSamples)
                        t.s.samples.push_back({cursor, sz, dts, dts + cto, !(sf & 0x10000)});
                    t.s.sampleCount = t.s.sampleCount.value_or(0) + 1;
                    cursor += sz;
                    dts += dur;
                    t.fragDuration += dur;
                }
            }
            t.lastDts = dts;
            prevEnd = cursor;
        }
    }
}

void setFrameRate(Trak& t) {
    Stream& s = t.s;
    if (s.kind != StreamKind::Video || !s.timescale) return;
    std::optional<int64_t> delta;
    bool constant = true;
    if (s.samples.size() >= 2) {
        std::vector<int64_t> dts;
        dts.reserve(s.samples.size());
        for (auto& sm : s.samples) dts.push_back(sm.dts);
        std::sort(dts.begin(), dts.end());
        // Ignore the final delta: muxers often shorten the last sample.
        size_t deltas = dts.size() - 1;
        if (deltas >= 2) --deltas;
        for (size_t i = 1; i <= deltas; ++i) {
            int64_t d = dts[i] - dts[i - 1];
            if (!delta) delta = d;
            else if (*delta != d) {
                constant = false;
                break;
            }
        }
    } else if (t.stbl) {
        if (const Node* stts = t.stbl->findChild("stts")) {
            auto cnt = fieldU(stts, "entry_count");
            auto first = fieldStr(stts, "entry[0]");
            if (cnt == 1 || cnt == 2) {
                auto p = first.find("sample_delta=");
                if (p != std::string::npos) delta = std::stoll(first.substr(p + 13));
            } else {
                constant = false;
            }
        }
    }
    if (constant && delta && *delta > 0) s.frameRate = double(s.timescale) / double(*delta);
}

std::string brandName(const std::string& major, const std::string& compat, bool frag) {
    std::string n;
    if (major == "qt  ") n = "QuickTime";
    else if (major == "M4A " || major == "M4B " || major == "M4P ") n = "M4A";
    else if (major == "M4V " || major == "M4VH" || major == "M4VP") n = "M4V";
    else if (major.starts_with("3gp") || major.starts_with("3ge") || major.starts_with("3gg")) n = "3GP";
    else if (major.starts_with("3g2")) n = "3G2";
    else if (major == "heic" || major == "heix" || major == "mif1" || major == "msf1" || major == "avif" ||
             major == "heis")
        n = "HEIF";
    else if (major == "crx ") n = "Canon CR3";
    else if (major == "f4v ") n = "F4V";
    else if (major == "dash" || major == "msdh" || major == "cmfc") n = "MP4 (DASH)";
    else n = "MP4";
    (void)compat;
    if (frag) n += ", fragmented";
    return n;
}

}  // namespace

void buildStreams(const ByteSource& src, Analysis& a, const Options& opt) {
    Ctx c;
    c.src = &src;
    c.a = &a;
    c.opt = opt;
    const Node* root = a.root.get();
    const Node* moov = root->findChild("moov");
    bool frag = false;
    for (const auto& ch : root->children)
        if (ch->name == "moof") frag = true;

    // formatDetail
    const Node* ftyp = root->findChild("ftyp");
    if (!ftyp) ftyp = root->findChild("styp");
    if (ftyp) {
        auto major = fieldStr(ftyp, "major_brand");
        auto compat = fieldStr(ftyp, "compatible_brands");
        a.formatDetail = std::format("{} (major {}{}{})", brandName(major, compat, frag), major,
                                     compat.empty() ? "" : ", compatible ", compat);
    } else {
        a.formatDetail = frag ? "QuickTime (no ftyp), fragmented" : "QuickTime (no ftyp)";
    }

    if (!moov) {
        if (!root->children.empty())
            addDiag(c, a.root.get(), "moov-missing", Severity::Error, "No movie box (moov)",
                    "The moov box holds every track's description and sample index. Without it no player can "
                    "locate or decode the media, even if the media data is present. This is typical of a "
                    "recording that was interrupted before it was finalized.");
        return;
    }
    const Node* mvhd = moov->findChild("mvhd");
    const uint64_t movieTs = fieldU(mvhd, "timescale");

    std::vector<Trak> traks;
    for (const auto& ch : kids(moov)) {
        if (ch->name != "trak") continue;
        const Node* trak = ch.get();
        Trak t;
        t.trak = trak;
        Stream& s = t.s;
        s.index = int(traks.size());
        s.node = const_cast<Node*>(trak);
        const Node* tkhd = trak->findChild("tkhd");
        s.id = fieldU(tkhd, "track_ID");
        if (tkhd) s.isEnabled = (fieldU(tkhd, "flags") & 1) != 0;
        const Node* mdia = trak->findChild("mdia");
        const Node* mdhd = child(mdia, "mdhd");
        const Node* hdlr = child(mdia, "hdlr");
        s.timescale = fieldU(mdhd, "timescale");
        uint64_t dur = fieldU(mdhd, "duration");
        bool unknownDur = dur == 0xffffffffull || dur == ~0ull;
        if (s.timescale && dur && !unknownDur) s.durationSec = double(dur) / double(s.timescale);
        s.language = fieldStr(mdhd, "language");
        if (auto* el = child(mdia, "elng")) {
            auto v = fieldStr(el, "extended_language");
            if (!v.empty()) s.language = v;
        }
        s.handler = fieldStr(hdlr, "handler_type");
        s.kind = kindFor(s.handler);
        s.name = fieldStr(hdlr, "name");
        const Node* udta = trak->findChild("udta");
        if (auto* nm = child(udta, "name")) {
            auto v = fieldStr(nm, "value");
            if (!v.empty()) s.name = v;
        }
        collectTags(src, udta, s.tags);
        if (udta)
            for (const auto& k : kids(udta))
                if (k->name == "kind") s.tags["kind"] = fieldStr(k.get(), "schemeURI") + " " + fieldStr(k.get(), "value");

        t.stbl = path(mdia, {"minf", "stbl"});
        const Node* stsd = child(t.stbl, "stsd");
        const Node* entry = nullptr;
        if (stsd)
            for (const auto& e : kids(stsd))
                if (e->name != "(trailing)") {
                    entry = e.get();
                    break;
                }
        if (entry) {
            s.codecTag = entry->name;
            std::string tag = entry->name;
            if (tag == "encv" || tag == "enca" || tag == "encs" || tag == "enct") {
                auto orig = fieldStr(path(entry, {"sinf", "frma"}), "data_format");
                if (!orig.empty()) tag = orig;
            }
            s.codec = codecFor(tag);
            if (s.kind == StreamKind::Unknown) {
                if (s.codec == "timecode") s.kind = StreamKind::Timecode;
            }
            if (auto* w = entry->findField("width")) {
                s.width = uint32_t(fieldU(entry, "width"));
                s.height = uint32_t(fieldU(entry, "height"));
                (void)w;
            }
            if (entry->findField("channelcount")) {
                s.channels = uint32_t(fieldU(entry, "channelcount"));
                s.sampleRate = uint32_t(fieldU(entry, "samplerate"));
                s.bitsPerSample = uint32_t(fieldU(entry, "samplesize"));
                if (entry->findField("audioSampleRate")) {
                    if (auto* f = entry->findField("audioSampleRate"))
                        if (auto* d = std::get_if<double>(&f->value)) s.sampleRate = uint32_t(*d);
                    s.channels = uint32_t(fieldU(entry, "numAudioChannels"));
                    s.bitsPerSample = uint32_t(fieldU(entry, "constBitsPerChannel"));
                }
                // 16.16 rate saturates above 65535 Hz; the timescale is the real rate then.
                if (s.sampleRate && *s.sampleRate == 0 && s.timescale) s.sampleRate = uint32_t(s.timescale);
            }
            static const char* kConfigs[] = {"avcC", "hvcC", "av1C", "vpcC", "esds", "dOps", "dfLa", "dac3",
                                             "dec3", "dac4", "alac", "vvcC", "dvcC", "dvvC", "glbl", "SMI "};
            const Node* holder = entry;
            if (const Node* wave = entry->findChild("wave")) {
                for (auto* k : {"esds", "alac"})
                    if (wave->findChild(k)) holder = wave;
            }
            for (auto* k : kConfigs)
                if (const Node* cfg = holder->findChild(k)) {
                    s.codecConfig = ByteRange{cfg->range.offset + cfg->headerSize, cfg->range.size - cfg->headerSize};
                    break;
                }
            if (s.codec == "aac") {
                const Node* esds = holder->findChild("esds");
                auto oti = fieldU(esds, "objectTypeIndication", 0x40);
                if (oti == 0x6B || oti == 0x69) s.codec = "mp3";
                else if (oti == 0xA5) s.codec = "ac3";
                else if (oti == 0xA6) s.codec = "eac3";
                else if (oti == 0xAD) s.codec = "opus";
                else if (oti == 0xDD) s.codec = "vorbis";
                if (s.channels == 0 || s.channels == 2) {
                    auto cc = fieldU(esds, "channelConfiguration", 0);
                    if (cc >= 1 && cc <= 7) s.channels = uint32_t(cc == 7 ? 8 : cc);
                }
            }
            if (s.codec == "opus") {
                if (auto* d = entry->findChild("dOps")) s.channels = uint32_t(fieldU(d, "OutputChannelCount"));
            }
        }
        if (tkhd && s.kind == StreamKind::Video && (!s.width || !*s.width)) {
            if (auto* f = tkhd->findField("width"))
                if (auto* d = std::get_if<double>(&f->value)) s.width = uint32_t(*d);
            if (auto* f = tkhd->findField("height"))
                if (auto* d = std::get_if<double>(&f->value)) s.height = uint32_t(*d);
        }
        readStartFromEdits(src, path(trak, {"edts", "elst"}), movieTs, s);
        traks.push_back(std::move(t));
    }

    for (auto& t : traks) buildTableSamples(c, t, opt);
    if (frag) buildFragmentSamples(c, a, traks, opt);
    for (auto& t : traks) {
        if (t.fragmented && !t.s.durationSec && t.s.timescale && t.fragDuration)
            t.s.durationSec = double(t.lastDts) / double(t.s.timescale);
        setFrameRate(t);
    }

    // Track references, resolved to stream indexes.
    std::unordered_map<uint64_t, int> idToIndex;
    for (auto& t : traks) idToIndex[t.s.id] = t.s.index;
    for (auto& t : traks) {
        const Node* tref = t.trak->findChild("tref");
        if (!tref) continue;
        for (const auto& r : kids(tref)) {
            for (const auto& f : r->fields) {
                if (!f.name.starts_with("track_IDs[")) continue;
                StreamRef ref;
                ref.type = r->name;
                auto id = std::get_if<uint64_t>(&f.value) ? std::get<uint64_t>(f.value) : 0;
                if (auto it = idToIndex.find(id); it != idToIndex.end()) ref.target = it->second;
                else ref.targetId = std::format("track_ID {}", id);
                if (ref.type == "chap" && ref.target >= 0) {
                    auto& tgt = traks[size_t(ref.target)].s;
                    if (tgt.kind == StreamKind::Subtitle || tgt.kind == StreamKind::Unknown)
                        tgt.kind = StreamKind::Chapters;
                }
                t.s.refs.push_back(std::move(ref));
            }
        }
    }

    // Movie-level tags and duration.
    collectTags(src, moov->findChild("udta"), a.tags);
    collectTags(src, moov, a.tags);  // ISO places meta directly under moov too
    uint64_t md = fieldU(mvhd, "duration");
    if (movieTs && md && md != 0xffffffffull && md != ~0ull) a.containerDurationSec = double(md) / double(movieTs);
    if (!a.containerDurationSec) {
        if (const Node* mehd = path(moov, {"mvex", "mehd"}); mehd && movieTs) {
            auto fd = fieldU(mehd, "fragment_duration");
            if (fd) a.containerDurationSec = double(fd) / double(movieTs);
        }
    }
    if (!a.containerDurationSec) {
        double mx = 0;
        for (auto& t : traks)
            if (t.s.durationSec) mx = std::max(mx, *t.s.durationSec);
        if (mx > 0) a.containerDurationSec = mx;
    }

    for (auto& t : traks) a.streams.push_back(std::move(t.s));
}

}  // namespace strata::isobmff
