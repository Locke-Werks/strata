// Matroska / WebM parser: EBML element tree, tracks, attachments, chapters,
// tags, and an optional block index. Clusters and Cues are expanded lazily,
// and runs of Clusters are skipped using the SeekHead, so opening a large file
// touches only its headers and index.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>

#include "../parsers.hpp"
#include "ebml.hpp"

namespace strata {
namespace {

using namespace mkv;

constexpr int kMaxDepth = 32;
constexpr size_t kMaxChildren = 200000;     // per master, so a corrupt master cannot run away
constexpr size_t kEagerBudget = 1000000;    // nodes built during the initial parse
constexpr size_t kLazyBudget = 500000;      // nodes built per lazy expansion
constexpr uint64_t kMaxStringRead = 4096;
constexpr uint64_t kMaxCrcSpan = 64ull << 20;
constexpr size_t kMaxSamples = 4000000;
constexpr uint64_t kMaxScanSteps = 50000000;

// ---------------------------------------------------------------- vints

enum class VErr { None, Eof, Bad };

struct Vint {
    uint64_t value = 0;
    unsigned len = 0;
    bool allOnes = false;
};

VErr readVint(const ByteSource& s, uint64_t pos, uint64_t end, bool keepMarker, unsigned maxLen, Vint& out) {
    if (pos >= end) return VErr::Eof;
    auto first = s.view(pos, 1);
    if (first.empty()) return VErr::Eof;
    uint8_t b = first[0];
    if (b == 0) return VErr::Bad;
    unsigned len = static_cast<unsigned>(std::countl_zero(b)) + 1;
    if (len > maxLen) return VErr::Bad;
    if (end - pos < len) return VErr::Eof;
    auto d = s.view(pos, len);
    if (d.size() < len) return VErr::Eof;
    uint8_t mask = static_cast<uint8_t>(0xFF >> len);
    uint64_t v = keepMarker ? b : (b & mask);
    bool ones = (b & mask) == mask;
    for (unsigned i = 1; i < len; ++i) {
        v = (v << 8) | d[i];
        ones = ones && d[i] == 0xFF;
    }
    out = {v, len, ones};
    return VErr::None;
}

struct Header {
    uint64_t id = 0;
    unsigned idLen = 0;
    uint64_t size = 0;
    unsigned sizeLen = 0;
    bool unknown = false;
    [[nodiscard]] unsigned len() const { return idLen + sizeLen; }
};

VErr readHeader(const ByteSource& s, uint64_t pos, uint64_t end, Header& h) {
    Vint id, sz;
    if (auto e = readVint(s, pos, end, true, 4, id); e != VErr::None) return e;
    if (id.allOnes) return VErr::Bad;  // reserved ID
    if (auto e = readVint(s, pos + id.len, end, false, 8, sz); e != VErr::None) return e;
    h = {id.value, id.len, sz.value, sz.len, sz.allOnes};
    return VErr::None;
}

bool isLevel1(uint64_t id) {
    switch (id) {
        case id::SeekHead: case id::Info: case id::Tracks: case id::Cues: case id::Chapters:
        case id::Tags: case id::Attachments: case id::Cluster: case id::Segment: case id::EBML:
            return true;
        default:
            return false;
    }
}

// End of an unknown-size element: the first sibling-or-higher element ID, as
// live muxers write Segment and Cluster with no size and rely on that.
uint64_t findUnknownEnd(const ByteSource& s, uint64_t p, uint64_t limit, uint64_t ownId) {
    for (uint64_t steps = 0; p < limit && steps < kMaxScanSteps; ++steps) {
        Header h;
        auto e = readHeader(s, p, limit, h);
        if (e == VErr::Eof) return limit;
        if (e == VErr::Bad) return p;
        if (isLevel1(h.id) && !(ownId == id::Segment && h.id != id::Segment && h.id != id::EBML)) return p;
        if (h.unknown) return limit;
        uint64_t ds = p + h.len();
        if (h.size > limit - std::min(ds, limit)) return limit;
        p = ds + h.size;
    }
    return std::min(p, limit);
}

uint32_t crc32(std::span<const uint8_t> d) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (uint8_t b : d) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------- tree

struct Ctx {
    const ByteSource& src;
    Analysis* a;  // null inside lazy expansion, which may outlive the parse call
    uint64_t fileSize;
    size_t budget;
    uint64_t lazyThreshold;
};

void damage(Ctx& c, Node& at, std::string id, Severity sev, std::string title, std::string why,
            std::vector<std::string> evidence, std::optional<ByteRange> r = {}) {
    if (c.a) {
        Diagnostic d;
        d.id = std::move(id);
        d.severity = sev;
        d.title = std::move(title);
        d.explanation = std::move(why);
        d.evidence = std::move(evidence);
        d.range = r;
        c.a->addDiagnostic(std::move(d), &at);
    } else {
        std::string ev;
        for (auto& e : evidence) ev += (ev.empty() ? "" : "; ") + e;
        at.field("error", std::move(title), {}, r).note = ev;
    }
}

std::string idHex(uint64_t id) { return std::format("0x{:X}", id); }

std::string elementName(uint64_t id) {
    if (const auto* i = lookup(id)) return i->name;
    return std::format("Unknown {}", idHex(id));
}

std::string dateDisplay(int64_t ns) {
    using namespace std::chrono;
    auto tp = sys_days{year{2001} / January / 1} + nanoseconds{ns};
    return std::format("{:%Y-%m-%d %H:%M:%S} UTC", floor<seconds>(tp));
}

void decodeBlock(Ctx& c, Node& n, uint64_t ds, uint64_t de, bool simple) {
    Vint tn;
    if (readVint(c.src, ds, de, false, 8, tn) != VErr::None) {
        n.field("error", std::string("block header unreadable"));
        return;
    }
    n.field("TrackNumber", tn.value, {}, ByteRange{ds, tn.len});
    uint64_t p = ds + tn.len;
    Reader r(c.src, p, de);
    int16_t tc = r.s16be();
    uint8_t flags = r.u8();
    if (!r.ok()) {
        n.field("error", std::string("block header truncated"));
        return;
    }
    n.field("Timecode", int64_t{tc}, std::format("{} (relative to cluster)", tc), ByteRange{p, 2});
    n.field("Flags", uint64_t{flags}, std::format("0x{:02X}", flags), ByteRange{p + 2, 1});
    if (simple) n.field("Keyframe", (flags & 0x80) != 0);
    n.field("Invisible", (flags & 0x08) != 0);
    if (simple) n.field("Discardable", (flags & 0x01) != 0);
    static constexpr const char* kLacing[] = {"none", "Xiph", "fixed-size", "EBML"};
    unsigned lacing = (flags >> 1) & 3;
    n.field("Lacing", std::string(kLacing[lacing]));
    uint64_t frames = 1;
    if (lacing != 0) {
        uint8_t cnt = r.u8();
        if (!r.ok()) {
            n.field("error", std::string("lace count truncated"));
            return;
        }
        frames = uint64_t{cnt} + 1;
        n.field("Frames", frames, {}, ByteRange{p + 3, 1});
    } else {
        n.field("Frames", frames);
    }
}

void decodeLeaf(Ctx& c, Node& n, const ElementInfo* info, uint64_t id, uint64_t ds, uint64_t de) {
    uint64_t size = de - ds;
    ByteRange vr{ds, size};
    const std::string name = info ? info->name : "data";
    EType t = info ? info->type : EType::Binary;
    Reader r(c.src, ds, de);
    switch (t) {
        case EType::Uint:
        case EType::Int:
        case EType::Date: {
            if (size > 8) {
                n.field("error", std::format("integer of {} bytes exceeds 8", size));
                return;
            }
            uint64_t v = size ? r.uintBE(static_cast<unsigned>(size)) : 0;
            if (!r.ok()) return;
            if (t == EType::Uint) {
                n.field(name, v, {}, vr);
            } else {
                int64_t s = static_cast<int64_t>(v);
                if (size && size < 8) {
                    unsigned shift = static_cast<unsigned>(64 - size * 8);
                    s = static_cast<int64_t>(v << shift) >> shift;
                }
                n.field(name, s, t == EType::Date ? dateDisplay(s) : std::string{}, vr);
            }
            return;
        }
        case EType::Float: {
            double v = 0;
            if (size == 4) v = r.f32be();
            else if (size == 8) v = r.f64be();
            else if (size != 0) {
                n.field("error", std::format("float of {} bytes (must be 0, 4 or 8)", size));
                return;
            }
            if (r.ok()) n.field(name, v, std::format("{}", v), vr);
            return;
        }
        case EType::String:
        case EType::Utf8: {
            std::string s = r.str(std::min(size, kMaxStringRead));
            if (!r.ok()) return;
            n.field(name, std::move(s), {}, vr);
            return;
        }
        case EType::Master:
            return;
        case EType::Binary:
            break;
    }
    auto bytes = c.src.view(ds, std::min<uint64_t>(size, 32));
    n.field(name, hexString(bytes, 32), std::format("{} bytes: {}", size, hexString(bytes, 16)), vr);
    if (id == id::SimpleBlock) decodeBlock(c, n, ds, de, true);
    else if (id == id::Block) decodeBlock(c, n, ds, de, false);
    else if (id == id::SeekID && size <= 4 && size > 0) {
        uint64_t v = Reader(c.src, ds, de).uintBE(static_cast<unsigned>(size));
        n.field("SeekTarget", std::string(elementName(v)), {}, vr);
    }
}

void parseRange(Ctx& c, Node& parent, uint64_t start, uint64_t end, int depth);

struct Step {
    uint64_t next = 0;
    bool stop = false;
    Node* node = nullptr;
};

void makeLazy(Ctx& c, Node& n, uint64_t ds, uint64_t de, int depth) {
    n.expanded = false;
    const ByteSource* src = &c.src;
    uint64_t fs = c.fileSize, lt = c.lazyThreshold;
    n.expand = [src, fs, lt, ds, de, depth](Node& self) {
        Ctx lc{*src, nullptr, fs, kLazyBudget, lt};
        parseRange(lc, self, ds, de, depth + 1);
    };
}

void verifyCrc(Ctx& c, Node& parent, Node& crcNode, uint64_t crcDs, uint64_t crcDe, uint64_t coverEnd) {
    if (crcDe - crcDs != 4 || parent.truncated) return;
    if (coverEnd < crcDe || coverEnd - crcDe > kMaxCrcSpan) return;
    Reader r(c.src, crcDs, crcDe);
    uint32_t stored = r.u32le();
    if (!r.ok()) return;
    auto data = c.src.view(crcDe, coverEnd - crcDe);
    if (data.size() != coverEnd - crcDe) return;
    uint32_t actual = crc32(data);
    crcNode.field("Verified", stored == actual, stored == actual ? "match" : "mismatch");
    if (stored != actual)
        damage(c, crcNode, "ebml-crc-mismatch", Severity::Error, std::format("CRC-32 mismatch in {}", parent.name),
               "The checksum the muxer stored no longer matches the element's bytes, so this element was "
               "altered or damaged after writing. Players ignore the CRC, but the values read from it may be "
               "wrong.",
               {std::format("stored 0x{:08X}, computed 0x{:08X} over {} bytes", stored, actual,
                            coverEnd - crcDe)},
               ByteRange{crcDe, coverEnd - crcDe});
}

Step parseOne(Ctx& c, Node& parent, uint64_t pos, uint64_t end, int depth) {
    Step st;
    Header h;
    auto e = readHeader(c.src, pos, end, h);
    if (e == VErr::Eof) {
        if (end >= c.fileSize) {
            parent.truncated = true;
            damage(c, parent, "ebml-truncated", Severity::Error, "File ends inside an element header",
                   "The file stops partway through an element, which usually means an interrupted download "
                   "or copy. Everything after this point is missing.",
                   {std::format("{} trailing bytes at offset {}", end - pos, pos)}, ByteRange{pos, end - pos});
        } else {
            damage(c, parent, "ebml-element-overrun", Severity::Error,
                   std::format("Element header overruns {}", parent.name),
                   "An element header does not fit in the space its parent declares, so the parent's size or "
                   "the element itself is corrupt. Demuxers may lose sync here.",
                   {std::format("{} bytes left at offset {}", end - pos, pos)}, ByteRange{pos, end - pos});
        }
        st.stop = true;
        return st;
    }
    if (e == VErr::Bad) {
        damage(c, parent, "ebml-invalid-vint", Severity::Error, "Invalid EBML variable-length integer",
               "An element ID or size cannot be decoded, so the structure from here to the end of the parent "
               "cannot be followed. Players will skip or resync, losing whatever data lies in this span.",
               {std::format("bytes {} at offset {}", hexString(c.src.view(pos, 8), 8), pos)},
               ByteRange{pos, end - pos});
        st.stop = true;
        return st;
    }

    const ElementInfo* info = lookup(h.id);
    bool master = info && info->type == EType::Master;
    uint64_t ds = pos + h.len();
    uint64_t de;
    bool overrun = false;
    if (h.unknown) {
        de = master ? findUnknownEnd(c.src, ds, end, h.id) : end;
    } else if (h.size > end - ds) {
        overrun = true;
        de = end;
    } else {
        de = ds + h.size;
    }

    auto node = std::make_unique<Node>();
    node->kind = "element";
    node->name = elementName(h.id);
    node->label = info ? typeName(info->type) : "unknown";
    node->range = {pos, de - pos};
    node->headerSize = h.len();
    node->field("ID", h.id, idHex(h.id), ByteRange{pos, h.idLen});
    if (h.unknown)
        node->field("Size", std::string("unknown"), "unknown (live / streaming)", ByteRange{pos + h.idLen, h.sizeLen});
    else
        node->field("Size", h.size, {}, ByteRange{pos + h.idLen, h.sizeLen});
    Node& n = parent.add(std::move(node));
    st.node = &n;
    if (c.budget) --c.budget;

    if (overrun) {
        n.truncated = true;
        uint64_t declaredEnd = ds + h.size;
        if (declaredEnd > c.fileSize && end >= c.fileSize)
            damage(c, n, "ebml-truncated", Severity::Error, std::format("{} is truncated", n.name),
                   "The element declares more bytes than the file holds. The file was cut short, so data at "
                   "the end (often the last frames, the Cues index or Tags) is missing.",
                   {std::format("declared {} bytes, {} present", h.size, de - ds)});
        else
            damage(c, n, "ebml-element-overrun", Severity::Error,
                   std::format("{} overruns its parent {}", n.name, parent.name),
                   "The element's declared size extends past the end of its parent. One of the two sizes is "
                   "wrong, and a demuxer trusting either one will misread what follows.",
                   {std::format("declared end {}, parent ends at {}", declaredEnd, end)});
    }

    if (master) {
        bool lazy = h.id == id::Cluster || h.id == id::Cues || (de - ds) > c.lazyThreshold;
        if (depth >= kMaxDepth) {
            n.field("error", std::string("nesting too deep, children not parsed"));
        } else if (lazy) {
            makeLazy(c, n, ds, de, depth);
        } else {
            parseRange(c, n, ds, de, depth + 1);
        }
    } else {
        decodeLeaf(c, n, info, h.id, ds, de);
    }
    if (h.id == id::CRC32) verifyCrc(c, parent, n, ds, de, end);
    st.next = de;
    if (de <= pos) st.stop = true;
    return st;
}

void parseRange(Ctx& c, Node& parent, uint64_t start, uint64_t end, int depth) {
    uint64_t pos = start;
    for (size_t count = 0; pos < end; ++count) {
        if (count >= kMaxChildren || c.budget == 0) {
            parent.field("note", std::string("element limit reached, remaining children not listed"));
            return;
        }
        auto st = parseOne(c, parent, pos, end, depth);
        if (st.stop) return;
        pos = st.next;
    }
}

// ---------------------------------------------------------------- segment

struct SegState {
    uint64_t dataStart = 0, dataEnd = 0;
    std::map<uint64_t, uint64_t> targets;  // absolute position -> element ID
    bool haveSeek = false;
    std::vector<ByteRange> clusterRuns;
};

void collectSeek(const ByteSource& s, uint64_t pos, uint64_t segEnd, SegState& seg, int depth) {
    Header h;
    if (readHeader(s, pos, segEnd, h) != VErr::None || h.id != id::SeekHead || h.unknown) return;
    uint64_t ds = pos + h.len(), de = std::min(segEnd, ds + std::min(h.size, segEnd - std::min(ds, segEnd)));
    seg.haveSeek = true;
    uint64_t p = ds;
    for (size_t n = 0; p < de && n < 10000; ++n) {
        Header sk;
        if (readHeader(s, p, de, sk) != VErr::None || sk.unknown || sk.size > de - (p + sk.len())) return;
        uint64_t sds = p + sk.len(), sde = sds + sk.size;
        if (sk.id == id::Seek) {
            uint64_t sid = 0, spos = 0;
            bool hasId = false, hasPos = false;
            uint64_t q = sds;
            for (size_t m = 0; q < sde && m < 16; ++m) {
                Header f;
                if (readHeader(s, q, sde, f) != VErr::None || f.unknown || f.size > sde - (q + f.len())) break;
                uint64_t fds = q + f.len();
                if (f.size >= 1 && f.size <= 8) {
                    uint64_t v = Reader(s, fds, fds + f.size).uintBE(static_cast<unsigned>(f.size));
                    if (f.id == id::SeekID) sid = v, hasId = true;
                    if (f.id == id::SeekPosition) spos = v, hasPos = true;
                }
                q = fds + f.size;
            }
            if (hasId && hasPos && spos < segEnd - seg.dataStart) {
                uint64_t abs = seg.dataStart + spos;
                seg.targets[abs] = sid;
                if (sid == id::SeekHead && depth < 2 && abs != pos) collectSeek(s, abs, segEnd, seg, depth + 1);
            }
        }
        p = sde;
    }
}

bool targetValid(const ByteSource& s, uint64_t pos, uint64_t id, uint64_t end) {
    Header h;
    return readHeader(s, pos, end, h) == VErr::None && h.id == id;
}

// Without a SeekHead the cluster run has to be found by hopping cluster
// headers; that reads one header per cluster, never block data.
uint64_t scanClusterRun(const ByteSource& s, uint64_t pos, uint64_t end) {
    uint64_t p = pos;
    for (uint64_t steps = 0; p < end && steps < kMaxScanSteps; ++steps) {
        Header h;
        if (readHeader(s, p, end, h) != VErr::None) return p;
        if (h.id != id::Cluster && h.id != id::Void) return p;
        uint64_t ds = p + h.len();
        uint64_t next;
        if (h.unknown) next = findUnknownEnd(s, ds, end, h.id);
        else if (h.size > end - ds) return p;
        else next = ds + h.size;
        if (next <= p) return p;
        p = next;
    }
    return p;
}

void parseSegment(Ctx& c, Node& seg, SegState& st, int depth) {
    uint64_t pos = st.dataStart, end = st.dataEnd;
    for (size_t count = 0; pos < end; ++count) {
        if (count >= kMaxChildren || c.budget == 0) {
            seg.field("note", std::string("element limit reached, remaining children not listed"));
            return;
        }
        Header h;
        if (readHeader(c.src, pos, end, h) == VErr::None) {
            if (h.id == id::SeekHead) collectSeek(c.src, pos, end, st, 0);
            if (h.id == id::Cluster) {
                uint64_t runEnd = end;
                if (st.haveSeek) {
                    for (auto it = st.targets.upper_bound(pos); it != st.targets.end(); ++it)
                        if (it->first < end && it->second != id::Cluster && targetValid(c.src, it->first, it->second, end)) {
                            runEnd = it->first;
                            break;
                        }
                } else {
                    runEnd = scanClusterRun(c.src, pos, end);
                }
                if (runEnd > pos) {
                    auto& g = seg.addChild("group", "Clusters", {pos, runEnd - pos});
                    g.label = "Cluster run (expands on demand)";
                    g.field("Span", runEnd - pos, std::format("{} bytes", runEnd - pos));
                    makeLazy(c, g, pos, runEnd, depth);
                    st.clusterRuns.push_back({pos, runEnd - pos});
                    pos = runEnd;
                    continue;
                }
            }
        }
        auto s = parseOne(c, seg, pos, end, depth + 1);
        if (s.node && s.node->name == "Cluster") st.clusterRuns.push_back(s.node->range);
        if (s.stop) return;
        pos = s.next;
    }
}

// ---------------------------------------------------------------- lookups

const Node* child(const Node& n, std::string_view name) {
    for (const auto& ch : n.children)
        if (ch->name == name) return ch.get();
    return nullptr;
}

const FieldValue* leafValue(const Node& n, std::string_view name) {
    const Node* ch = child(n, name);
    if (!ch) return nullptr;
    const Field* f = ch->findField(name);
    return f ? &f->value : nullptr;
}

std::optional<uint64_t> getU(const Node& n, std::string_view name) {
    if (auto* v = leafValue(n, name)) {
        if (auto* u = std::get_if<uint64_t>(v)) return *u;
        if (auto* i = std::get_if<int64_t>(v)) return static_cast<uint64_t>(*i);
    }
    return std::nullopt;
}

std::optional<double> getF(const Node& n, std::string_view name) {
    if (auto* v = leafValue(n, name))
        if (auto* d = std::get_if<double>(v)) return *d;
    return std::nullopt;
}

std::optional<std::string> getS(const Node& n, std::string_view name) {
    if (auto* v = leafValue(n, name))
        if (auto* s = std::get_if<std::string>(v)) return *s;
    return std::nullopt;
}

std::optional<ByteRange> payload(const Node& n, std::string_view name) {
    const Node* ch = child(n, name);
    if (!ch || ch->truncated) return std::nullopt;
    return ByteRange{ch->range.offset + ch->headerSize, ch->range.size - ch->headerSize};
}

void leavesToTags(const Node& n, const std::string& prefix, std::map<std::string, std::string>& tags) {
    for (const auto& ch : n.children) {
        if (ch->label == "master") {
            leavesToTags(*ch, prefix + ch->name + ".", tags);
        } else if (const Field* f = ch->findField(ch->name)) {
            tags[prefix + ch->name] = f->display;
        }
    }
}

std::string mapCodec(const std::string& cid, std::optional<uint64_t> bitDepth) {
    struct M { const char* id; const char* codec; };
    static constexpr M exact[] = {
        {"V_MPEG4/ISO/AVC", "h264"}, {"V_MPEGH/ISO/HEVC", "hevc"}, {"V_MPEGI/ISO/VVC", "vvc"},
        {"V_AV1", "av1"}, {"V_VP8", "vp8"}, {"V_VP9", "vp9"}, {"V_MPEG1", "mpeg1video"},
        {"V_MPEG2", "mpeg2video"}, {"V_MPEG4/ISO/SP", "mpeg4"}, {"V_MPEG4/ISO/ASP", "mpeg4"},
        {"V_MPEG4/ISO/AP", "mpeg4"}, {"V_MPEG4/MS/V3", "msmpeg4v3"}, {"V_THEORA", "theora"},
        {"V_PRORES", "prores"}, {"V_FFV1", "ffv1"}, {"V_UNCOMPRESSED", "rawvideo"},
        {"V_MS/VFW/FOURCC", "vfw"}, {"V_DIRAC", "dirac"}, {"V_MJPEG", "mjpeg"},
        {"A_OPUS", "opus"}, {"A_VORBIS", "vorbis"}, {"A_FLAC", "flac"}, {"A_AC3", "ac3"},
        {"A_AC3/BSID9", "ac3"}, {"A_AC3/BSID10", "ac3"}, {"A_EAC3", "eac3"}, {"A_TRUEHD", "truehd"},
        {"A_MLP", "mlp"}, {"A_MPEG/L3", "mp3"}, {"A_MPEG/L2", "mp2"}, {"A_MPEG/L1", "mp1"},
        {"A_ALAC", "alac"}, {"A_TTA1", "tta"}, {"A_WAVPACK4", "wavpack"}, {"A_MS/ACM", "acm"},
        {"A_QUICKTIME/QDM2", "qdm2"}, {"A_ATRAC/AT1", "atrac1"},
        {"S_TEXT/UTF8", "subrip"}, {"S_TEXT/ASCII", "subrip"}, {"S_TEXT/ASS", "ass"}, {"S_ASS", "ass"},
        {"S_TEXT/SSA", "ssa"}, {"S_SSA", "ssa"}, {"S_TEXT/WEBVTT", "webvtt"}, {"S_TEXT/USF", "usf"},
        {"S_HDMV/PGS", "hdmv_pgs_subtitle"}, {"S_HDMV/TEXTST", "hdmv_text_subtitle"},
        {"S_VOBSUB", "dvd_subtitle"}, {"S_DVBSUB", "dvb_subtitle"}, {"S_KATE", "kate"},
        {"S_ARIBSUB", "arib_caption"}, {"S_IMAGE/BMP", "bmp"},
        {"D_WEBVTT/SUBTITLES", "webvtt"}, {"D_WEBVTT/CAPTIONS", "webvtt"},
        {"D_WEBVTT/DESCRIPTIONS", "webvtt"}, {"D_WEBVTT/METADATA", "webvtt"},
    };
    for (const auto& m : exact)
        if (cid == m.id) return m.codec;
    if (cid.starts_with("A_AAC")) return "aac";
    if (cid.starts_with("A_DTS")) return "dts";
    if (cid.starts_with("A_REAL/")) return "real_audio";
    if (cid.starts_with("V_REAL/")) return "real_video";
    if (cid.starts_with("A_PCM/")) {
        unsigned bd = static_cast<unsigned>(bitDepth.value_or(16));
        if (cid == "A_PCM/INT/LIT") return bd == 8 ? "pcm_u8" : std::format("pcm_s{}le", bd);
        if (cid == "A_PCM/INT/BIG") return bd == 8 ? "pcm_u8" : std::format("pcm_s{}be", bd);
        if (cid == "A_PCM/FLOAT/IEEE") return std::format("pcm_f{}le", bd == 64 ? 64 : 32);
        return "pcm";
    }
    return {};
}

StreamKind kindOf(std::optional<uint64_t> type, const std::string& cid) {
    switch (type.value_or(0)) {
        case 1: return StreamKind::Video;
        case 2: return StreamKind::Audio;
        case 0x11: return StreamKind::Subtitle;
        case 0x10: case 0x12: case 0x20: return StreamKind::Data;
        case 0x21: return StreamKind::Metadata;
        default: break;
    }
    if (cid.starts_with("V_")) return StreamKind::Video;
    if (cid.starts_with("A_")) return StreamKind::Audio;
    if (cid.starts_with("S_") || cid.starts_with("D_WEBVTT")) return StreamKind::Subtitle;
    return StreamKind::Unknown;
}

void buildTrackStream(const Node& te, uint64_t tsScale, std::vector<Stream>& out) {
    Stream s;
    s.node = const_cast<Node*>(&te);
    s.id = getU(te, "TrackNumber").value_or(0);
    std::string cid = getS(te, "CodecID").value_or("");
    s.codecTag = cid;
    const Node* audio = child(te, "Audio");
    const Node* video = child(te, "Video");
    std::optional<uint64_t> bitDepth = audio ? getU(*audio, "BitDepth") : std::nullopt;
    s.codec = mapCodec(cid, bitDepth);
    s.kind = kindOf(getU(te, "TrackType"), cid);
    s.handler = getS(te, "CodecName").value_or("");
    s.name = getS(te, "Name").value_or("");
    if (auto b = getS(te, "LanguageBCP47"); b && !b->empty()) s.language = *b;
    else s.language = getS(te, "Language").value_or("eng");  // spec default
    s.isEnabled = getU(te, "FlagEnabled").value_or(1) != 0;
    s.isDefault = getU(te, "FlagDefault").value_or(1) != 0;
    s.isForced = getU(te, "FlagForced").value_or(0) != 0;
    s.hearingImpaired = getU(te, "FlagHearingImpaired").value_or(0) != 0;
    s.visualImpaired = getU(te, "FlagVisualImpaired").value_or(0) != 0;
    s.commentary = getU(te, "FlagCommentary").value_or(0) != 0;
    s.original = getU(te, "FlagOriginal").value_or(0) != 0;
    s.timescale = tsScale ? static_cast<uint64_t>(std::llround(1e9 / static_cast<double>(tsScale))) : 0;
    if (video) {
        if (auto w = getU(*video, "PixelWidth")) s.width = static_cast<uint32_t>(*w);
        if (auto h = getU(*video, "PixelHeight")) s.height = static_cast<uint32_t>(*h);
        if (auto fr = getF(*video, "FrameRate"); fr && *fr > 0) s.frameRate = *fr;
        leavesToTags(*video, "Video.", s.tags);
    }
    if (auto dd = getU(te, "DefaultDuration"); dd && *dd > 0) {
        if (s.kind == StreamKind::Video && !s.frameRate) s.frameRate = 1e9 / static_cast<double>(*dd);
        s.tags["DefaultDuration"] = std::to_string(*dd);
    }
    if (audio) {
        double sf = getF(*audio, "SamplingFrequency").value_or(8000.0);
        if (auto o = getF(*audio, "OutputSamplingFrequency"); o && *o > 0) sf = *o;
        s.sampleRate = static_cast<uint32_t>(std::llround(sf));
        s.channels = static_cast<uint32_t>(getU(*audio, "Channels").value_or(1));
        if (bitDepth) s.bitsPerSample = static_cast<uint32_t>(*bitDepth);
    }
    s.codecConfig = payload(te, "CodecPrivate");
    if (auto uid = getU(te, "TrackUID")) s.tags["TrackUID"] = std::to_string(*uid);
    for (const char* k : {"CodecDelay", "SeekPreRoll", "FlagLacing", "FlagTextDescriptions", "MaxBlockAdditionID"})
        if (auto v = getU(te, k)) s.tags[k] = std::to_string(*v);
    if (const Node* ce = child(te, "ContentEncodings")) leavesToTags(*ce, "ContentEncodings.", s.tags);
    int bam = 0;
    for (const auto& ch : te.children)
        if (ch->name == "BlockAdditionMapping") leavesToTags(*ch, std::format("BlockAdditionMapping[{}].", bam++), s.tags);
    if (auto link = getU(te, "AttachmentLink")) s.tags["AttachmentLink"] = std::to_string(*link);
    out.push_back(std::move(s));
}

void collectSimpleTags(const Node& n, const std::string& prefix, std::map<std::string, std::string>& tags) {
    for (const auto& st : n.children) {
        if (st->name != "SimpleTag") continue;
        std::string name = getS(*st, "TagName").value_or("");
        if (name.empty()) continue;
        std::string key = prefix + name;
        if (auto v = getS(*st, "TagString")) tags[key] = *v;
        else if (const Node* b = child(*st, "TagBinary")) tags[key] = std::format("<binary, {} bytes>", b->range.size - b->headerSize);
        collectSimpleTags(*st, key + "/", tags);
    }
}

size_t countChapters(const Node& n, std::map<std::string, std::string>& tags, size_t& index, int depth) {
    size_t count = 0;
    if (depth > 16) return 0;
    for (const auto& ch : n.children) {
        if (ch->name != "ChapterAtom") continue;
        ++count;
        uint64_t start = getU(*ch, "ChapterTimeStart").value_or(0);
        std::string title;
        if (const Node* disp = child(*ch, "ChapterDisplay")) title = getS(*disp, "ChapString").value_or("");
        tags[std::format("chapter.{:03}", ++index)] = std::format("{:.3f}s {}", static_cast<double>(start) / 1e9, title);
        count += countChapters(*ch, tags, index, depth + 1);
    }
    return count;
}

// ---------------------------------------------------------------- block index

struct BlockWalk {
    const ByteSource& src;
    std::unordered_map<uint64_t, Stream*> byTrack;
    size_t total = 0;
};

void addSample(BlockWalk& w, uint64_t ds, uint64_t de, int64_t clusterTs, bool simple, bool hasRef) {
    Vint tn;
    if (readVint(w.src, ds, de, false, 8, tn) != VErr::None) return;
    Reader r(w.src, ds + tn.len, de);
    int16_t tc = r.s16be();
    uint8_t flags = r.u8();
    if (!r.ok()) return;
    auto it = w.byTrack.find(tn.value);
    if (it == w.byTrack.end()) return;
    uint64_t off = ds + tn.len + 3;
    int64_t pts = clusterTs + tc;
    bool key = simple ? (flags & 0x80) != 0 : !hasRef;
    it->second->samples.push_back({off, de - off, pts, pts, key});
    ++w.total;
}

void walkCluster(BlockWalk& w, uint64_t ds, uint64_t de) {
    int64_t clusterTs = 0;
    uint64_t p = ds;
    while (p < de && w.total < kMaxSamples) {
        Header h;
        if (readHeader(w.src, p, de, h) != VErr::None || h.unknown) return;
        uint64_t cds = p + h.len();
        if (h.size > de - cds) return;
        uint64_t cde = cds + h.size;
        if (h.id == id::Timestamp && h.size <= 8 && h.size > 0) {
            clusterTs = static_cast<int64_t>(Reader(w.src, cds, cde).uintBE(static_cast<unsigned>(h.size)));
        } else if (h.id == id::SimpleBlock) {
            addSample(w, cds, cde, clusterTs, true, false);
        } else if (h.id == id::BlockGroup) {
            uint64_t bds = 0, bde = 0;
            bool hasRef = false;
            uint64_t q = cds;
            for (size_t n = 0; q < cde && n < 64; ++n) {
                Header g;
                if (readHeader(w.src, q, cde, g) != VErr::None || g.unknown || g.size > cde - (q + g.len())) break;
                uint64_t gds = q + g.len();
                if (g.id == id::Block) bds = gds, bde = gds + g.size;
                if (g.id == id::ReferenceBlock) hasRef = true;
                q = gds + g.size;
            }
            if (bde > bds) addSample(w, bds, bde, clusterTs, false, hasRef);
        }
        p = cde;
    }
}

void walkRun(BlockWalk& w, ByteRange run) {
    uint64_t p = run.offset, end = run.end();
    while (p < end && w.total < kMaxSamples) {
        Header h;
        if (readHeader(w.src, p, end, h) != VErr::None) return;
        uint64_t ds = p + h.len();
        uint64_t de;
        if (h.unknown) de = findUnknownEnd(w.src, ds, end, h.id);
        else de = h.size > end - ds ? end : ds + h.size;
        if (h.id == id::Cluster) walkCluster(w, ds, de);
        if (de <= p) return;
        p = de;
    }
}

// ---------------------------------------------------------------- parser

std::string docTypeOf(const ByteSource& src) {
    Header h;
    if (readHeader(src, 0, std::min<uint64_t>(src.size(), 4096), h) != VErr::None || h.id != id::EBML) return {};
    uint64_t end = std::min<uint64_t>(src.size(), h.len() + std::min<uint64_t>(h.size, 4096));
    uint64_t p = h.len();
    for (int n = 0; p < end && n < 64; ++n) {
        Header f;
        if (readHeader(src, p, end, f) != VErr::None || f.unknown || f.size > end - (p + f.len())) break;
        if (f.id == id::DocType) return Reader(src, p + f.len(), p + f.len() + f.size).str(std::min<uint64_t>(f.size, 64));
        p += f.len() + f.size;
    }
    return {};
}

class MatroskaParser final : public ContainerParser {
public:
    std::string_view id() const override { return "matroska"; }

    int probe(const ByteSource& src) const override {
        auto m = src.view(0, 4);
        if (m.size() < 4 || m[0] != 0x1A || m[1] != 0x45 || m[2] != 0xDF || m[3] != 0xA3) return 0;
        std::string dt = docTypeOf(src);
        if (dt == "matroska" || dt == "webm") return 100;
        return 40;  // EBML, but some other or unreadable DocType
    }

    void parse(const ByteSource& src, Analysis& out, const Options& opt) const override {
        out.format = "matroska";
        out.fileSize = src.size();
        out.root = std::make_unique<Node>();
        Node& root = *out.root;
        root.kind = "file";
        root.name = "file";
        root.range = {0, src.size()};

        Ctx c{src, &out, src.size(), kEagerBudget, std::max<uint64_t>(opt.lazyThreshold, 1)};
        std::vector<SegState> segs;
        uint64_t pos = 0, end = src.size();
        for (size_t count = 0; pos < end && count < 1024; ++count) {
            Header h;
            if (readHeader(src, pos, end, h) == VErr::None && h.id == id::Segment) {
                SegState st;
                st.dataStart = pos + h.len();
                bool overrun = !h.unknown && h.size > end - st.dataStart;
                st.dataEnd = (h.unknown || overrun) ? end : st.dataStart + h.size;
                auto& seg = root.addChild("element", "Segment", {pos, st.dataEnd - pos}, h.len());
                seg.label = "master";
                seg.field("ID", h.id, idHex(h.id), ByteRange{pos, h.idLen});
                if (h.unknown) seg.field("Size", std::string("unknown"), "unknown (live / streaming)", ByteRange{pos + h.idLen, h.sizeLen});
                else seg.field("Size", h.size, {}, ByteRange{pos + h.idLen, h.sizeLen});
                if (overrun) {
                    seg.truncated = true;
                    damage(c, seg, "ebml-truncated", Severity::Error, "Segment is truncated",
                           "The Segment declares more bytes than the file holds, so the file was cut short. The "
                           "last frames and any trailing index (Cues) or Tags are missing, and seeking may fail.",
                           {std::format("declared {} bytes, {} present", h.size, end - st.dataStart)});
                }
                parseSegment(c, seg, st, 1);
                segs.push_back(std::move(st));
                if (st.dataEnd <= pos) break;
                pos = segs.back().dataEnd;
                continue;
            }
            auto s = parseOne(c, root, pos, end, 0);
            if (s.stop) break;
            pos = s.next;
        }

        std::string dt = docTypeOf(src);
        out.formatDetail = dt == "webm" ? "WebM" : "Matroska";

        Node* seg = nullptr;
        for (auto& ch : root.children)
            if (ch->name == "Segment") { seg = ch.get(); break; }
        if (!seg) return;

        uint64_t tsScale = 1000000;
        if (const Node* info = child(*seg, "Info")) {
            tsScale = getU(*info, "TimestampScale").value_or(1000000);
            if (tsScale == 0) tsScale = 1000000;
            if (auto d = getF(*info, "Duration"); d && *d >= 0)
                out.containerDurationSec = *d * static_cast<double>(tsScale) / 1e9;
            for (const char* k : {"Title", "MuxingApp", "WritingApp"})
                if (auto v = getS(*info, k)) out.tags[k] = *v;
            if (const Node* du = child(*info, "DateUTC"))
                if (const Field* f = du->findField("DateUTC")) out.tags["DateUTC"] = f->display;
        }

        for (const auto& ch : seg->children)
            if (ch->name == "Tracks")
                for (const auto& te : ch->children)
                    if (te->name == "TrackEntry") buildTrackStream(*te, tsScale, out.streams);
        size_t trackCount = out.streams.size();

        std::unordered_map<uint64_t, size_t> attachByUid;
        for (const auto& ch : seg->children) {
            if (ch->name != "Attachments") continue;
            for (const auto& af : ch->children) {
                if (af->name != "AttachedFile") continue;
                Stream s;
                s.kind = StreamKind::Attachment;
                s.node = af.get();
                s.name = getS(*af, "FileName").value_or("");
                s.codec = getS(*af, "FileMediaType").value_or("");
                s.codecTag = s.codec;
                s.isDefault = false;
                auto uid = getU(*af, "FileUID");
                s.id = uid.value_or(0);
                if (uid) s.tags["FileUID"] = std::to_string(*uid);
                if (auto d = getS(*af, "FileDescription")) s.tags["FileDescription"] = *d;
                if (auto p = payload(*af, "FileData")) s.tags["FileData.size"] = std::to_string(p->size);
                if (uid) attachByUid[*uid] = out.streams.size();
                out.streams.push_back(std::move(s));
            }
        }
        for (size_t i = 0; i < trackCount; ++i) {
            auto it = out.streams[i].tags.find("AttachmentLink");
            if (it == out.streams[i].tags.end()) continue;
            auto a = attachByUid.find(std::stoull(it->second));
            if (a != attachByUid.end())
                out.streams[i].refs.push_back({"attachment", static_cast<int>(a->second), {}});
        }

        if (const Node* chap = child(*seg, "Chapters")) {
            Stream s;
            s.kind = StreamKind::Chapters;
            s.codec = "matroska_chapters";
            s.codecTag = "Chapters";
            s.node = const_cast<Node*>(chap);
            s.isDefault = false;
            size_t idx = 0, total = 0;
            for (const auto& ed : chap->children)
                if (ed->name == "EditionEntry") total += countChapters(*ed, s.tags, idx, 0);
            s.sampleCount = total;
            out.streams.push_back(std::move(s));
        }

        std::unordered_map<uint64_t, size_t> trackByUid;
        for (size_t i = 0; i < trackCount; ++i)
            if (auto it = out.streams[i].tags.find("TrackUID"); it != out.streams[i].tags.end())
                trackByUid[std::stoull(it->second)] = i;
        for (const auto& ch : seg->children) {
            if (ch->name != "Tags") continue;
            for (const auto& tag : ch->children) {
                if (tag->name != "Tag") continue;
                std::map<std::string, std::string>* dest = &out.tags;
                if (const Node* tg = child(*tag, "Targets")) {
                    if (auto tu = getU(*tg, "TagTrackUID"); tu && *tu) {
                        auto it = trackByUid.find(*tu);
                        if (it != trackByUid.end()) dest = &out.streams[it->second].tags;
                    } else if (auto au = getU(*tg, "TagAttachmentUID"); au && *au) {
                        auto it = attachByUid.find(*au);
                        if (it != attachByUid.end()) dest = &out.streams[it->second].tags;
                    }
                }
                collectSimpleTags(*tag, {}, *dest);
            }
        }

        if (opt.frameIndex && !segs.empty() && trackCount) {
            BlockWalk w{src, {}, 0};
            for (size_t i = 0; i < trackCount; ++i) w.byTrack.emplace(out.streams[i].id, &out.streams[i]);
            for (const auto& run : segs.front().clusterRuns) {
                if (w.total >= kMaxSamples) break;
                walkRun(w, run);
            }
            for (size_t i = 0; i < trackCount; ++i) {
                auto& s = out.streams[i];
                if (s.samples.empty()) continue;
                s.sampleCount = s.samples.size();
                auto [mn, mx] = std::minmax_element(s.samples.begin(), s.samples.end(),
                                                    [](const auto& a, const auto& b) { return a.pts < b.pts; });
                if (s.timescale) {
                    double tick = static_cast<double>(tsScale) / 1e9;
                    s.startSec = static_cast<double>(mn->pts) * tick;
                    double last = 0;
                    if (auto it = s.tags.find("DefaultDuration"); it != s.tags.end())
                        last = std::stod(it->second) / 1e9;
                    s.durationSec = static_cast<double>(mx->pts - mn->pts) * tick + last;
                }
            }
            if (w.total >= kMaxSamples)
                out.tags["matroska.frameIndex"] = std::format("truncated at {} blocks", kMaxSamples);
        }
    }
};

}  // namespace

std::unique_ptr<ContainerParser> makeMatroskaParser() { return std::make_unique<MatroskaParser>(); }

}  // namespace strata
