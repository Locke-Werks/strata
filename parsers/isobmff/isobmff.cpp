// ISO BMFF / QuickTime container parser: MP4, MOV, M4A, 3GP, fragmented MP4.
// The box walk is generic; per-box field decoding lives in boxes.cpp and
// stream assembly in streams.cpp.
#include <array>
#include <format>
#include <unordered_set>

#include "../parsers.hpp"
#include "internal.hpp"

namespace strata {
namespace isobmff {

namespace {

constexpr int kMaxDepth = 40;

uint32_t cc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) | (uint32_t(uint8_t(s[2])) << 8) |
           uint32_t(uint8_t(s[3]));
}

const char* labelFor(std::string_view t) {
    static const std::pair<std::string_view, const char*> kLabels[] = {
        {"ftyp", "File Type Box"}, {"styp", "Segment Type Box"}, {"moov", "Movie Box"},
        {"mvhd", "Movie Header Box"}, {"trak", "Track Box"}, {"tkhd", "Track Header Box"},
        {"tref", "Track Reference Box"}, {"edts", "Edit Box"}, {"elst", "Edit List Box"},
        {"mdia", "Media Box"}, {"mdhd", "Media Header Box"}, {"hdlr", "Handler Reference Box"},
        {"minf", "Media Information Box"}, {"vmhd", "Video Media Header"}, {"smhd", "Sound Media Header"},
        {"sthd", "Subtitle Media Header"}, {"nmhd", "Null Media Header"}, {"gmhd", "Generic Media Header"},
        {"dinf", "Data Information Box"}, {"dref", "Data Reference Box"}, {"stbl", "Sample Table Box"},
        {"stsd", "Sample Description Box"}, {"stts", "Decoding Time to Sample"},
        {"ctts", "Composition Time to Sample"}, {"cslg", "Composition to Decode"},
        {"stss", "Sync Sample Box"}, {"stps", "Partial Sync Samples"}, {"stsc", "Sample to Chunk"},
        {"stsz", "Sample Size Box"}, {"stz2", "Compact Sample Size Box"}, {"stco", "Chunk Offset Box"},
        {"co64", "Chunk Offset Box (64-bit)"}, {"sdtp", "Sample Dependency Type"},
        {"sgpd", "Sample Group Description"}, {"sbgp", "Sample to Group"}, {"udta", "User Data Box"},
        {"meta", "Meta Box"}, {"ilst", "Metadata Item List"}, {"keys", "Metadata Keys"},
        {"mvex", "Movie Extends Box"}, {"mehd", "Movie Extends Header"}, {"trex", "Track Extends Box"},
        {"moof", "Movie Fragment Box"}, {"mfhd", "Movie Fragment Header"}, {"traf", "Track Fragment Box"},
        {"tfhd", "Track Fragment Header"}, {"tfdt", "Track Fragment Decode Time"},
        {"trun", "Track Fragment Run"}, {"sidx", "Segment Index Box"}, {"mfra", "Movie Fragment Random Access"},
        {"tfra", "Track Fragment Random Access"}, {"mfro", "Movie Fragment Random Access Offset"},
        {"emsg", "Event Message Box"}, {"mdat", "Media Data Box"}, {"free", "Free Space Box"},
        {"skip", "Free Space Box"}, {"wide", "QuickTime Wide Atom"}, {"uuid", "User Extension Box"},
        {"avcC", "AVC Configuration"}, {"hvcC", "HEVC Configuration"}, {"av1C", "AV1 Configuration"},
        {"vpcC", "VP Codec Configuration"}, {"dvcC", "Dolby Vision Configuration"},
        {"dvvC", "Dolby Vision Configuration"}, {"esds", "Elementary Stream Descriptor"},
        {"dOps", "Opus Specific Box"}, {"dfLa", "FLAC Specific Box"}, {"dac3", "AC-3 Specific Box"},
        {"dec3", "E-AC-3 Specific Box"}, {"colr", "Colour Information"}, {"pasp", "Pixel Aspect Ratio"},
        {"clap", "Clean Aperture"}, {"mdcv", "Mastering Display Colour Volume"},
        {"clli", "Content Light Level"}, {"btrt", "Bit Rate Box"}, {"chan", "Channel Layout"},
        {"elng", "Extended Language Tag"}, {"chpl", "Chapter List (Nero)"}, {"pssh", "Protection System Header"},
        {"sinf", "Protection Scheme Info"}, {"frma", "Original Format"}, {"schm", "Scheme Type"},
        {"tenc", "Track Encryption"}, {"prft", "Producer Reference Time"}, {"kind", "Track Kind"},
    };
    for (auto& [k, v] : kLabels)
        if (k == t) return v;
    return "";
}

bool allZero(const ByteSource& src, uint64_t pos, uint64_t n) {
    auto b = src.view(pos, n);
    for (auto x : b)
        if (x) return false;
    return b.size() == n;
}

}  // namespace

std::string fourccText(uint32_t v) {
    std::string s;
    for (int i = 3; i >= 0; --i) {
        auto ch = uint8_t(v >> (i * 8));
        if (ch == 0xA9) s += "\xC2\xA9";
        else if (ch >= 0x20 && ch < 0x7f) s += char(ch);
        else s += std::format("\\x{:02x}", ch);
    }
    return s;
}

void addDiag(Ctx& c, Node* at, std::string id, Severity sev, std::string title, std::string explanation,
             std::vector<std::string> evidence, int stream) {
    if (!c.a) return;
    Diagnostic d;
    d.id = std::move(id);
    d.severity = sev;
    d.title = std::move(title);
    d.explanation = std::move(explanation);
    d.evidence = std::move(evidence);
    d.stream = stream;
    c.a->addDiagnostic(std::move(d), at);
}

bool isPureContainer(std::string_view t, std::string_view parent) {
    static const std::unordered_set<std::string_view> kContainers = {
        "moov", "trak", "edts", "mdia", "minf", "dinf", "stbl", "mvex", "moof", "traf", "mfra", "udta",
        "tref", "ilst", "sinf", "schi", "rinf", "gmhd", "tapt", "wave", "iprp", "ipco", "grpl", "trgr",
        "strk", "strd", "clip", "matt", "edts", "imap", "hnti", "hinf", "meco", "mere",
    };
    if (parent == "ilst") return true;  // every ilst item holds data/mean/name boxes
    if (t == "tmcd" && parent == "gmhd") return true;
    if (parent == "tref") return false;  // reference type boxes carry track IDs
    return kContainers.contains(t);
}

void parseChildren(Ctx& c, Node& parent, uint64_t start, uint64_t end, int depth) {
    const ByteSource& src = *c.src;
    if (end > src.size()) end = src.size();
    if (depth > kMaxDepth) {
        addDiag(c, &parent, "box-nesting-too-deep", Severity::Error, "Boxes nested implausibly deep",
                "Real files nest a few levels; this depth points at corrupt sizes that make payload bytes "
                "read as box headers. Parsing stopped here.",
                {std::format("depth {} at offset {}", depth, start)});
        return;
    }
    const bool parentAtEof = end >= src.size();
    uint64_t pos = start;
    while (pos < end) {
        if (c.boxBudget == 0) {
            addDiag(c, &parent, "box-count-limit", Severity::Warning, "Too many boxes to list",
                    "The structure walk stopped at its box budget; the rest of the file is not shown.");
            return;
        }
        --c.boxBudget;
        const uint64_t avail = end - pos;
        if (avail < 8) {
            // QuickTime terminates some atom lists with a 32-bit zero.
            if (allZero(src, pos, avail)) return;
            auto& t = parent.addChild("box", "(trailing)", {pos, avail}, 0);
            t.truncated = true;
            if (!parent.truncated)
                addDiag(c, &t, "box-header-truncated", Severity::Warning, "Bytes too short for a box header",
                        "A box header needs at least 8 bytes. Leftover bytes after the last box usually mean "
                        "the file or the parent box was cut short.",
                        {std::format("{} byte(s) at offset {}", avail, pos)});
            return;
        }
        Reader r(src, pos, end);
        const uint32_t size32 = r.u32be();
        const uint32_t type = r.u32be();
        uint64_t hdr = 8, size = size32;
        if (size32 == 1) {
            if (avail < 16) {
                auto& t = parent.addChild("box", fourccText(type), {pos, avail}, avail);
                t.truncated = true;
                addDiag(c, &t, "box-header-truncated", Severity::Error, "Box header cut short",
                        "The box declares a 64-bit size but the data ends inside the header.");
                return;
            }
            size = r.u64be();
            hdr = 16;
        } else if (size32 == 0) {
            size = avail;
        }
        const std::string name = fourccText(type);
        if (type == cc("uuid")) hdr += 16;
        if (size < hdr) {
            auto& t = parent.addChild("box", name, {pos, avail}, std::min(hdr, avail));
            t.truncated = true;
            t.field("declared_size", size, {}, ByteRange{pos, 4});
            addDiag(c, &t, "box-size-invalid", Severity::Error, std::format("Box '{}' has an impossible size", name),
                    "A box cannot be smaller than its own header. Everything after this point at this level "
                    "is unreadable, because the next box position is unknown.",
                    {std::format("declared size {} at offset {}, header needs {}", size, pos, hdr)});
            return;
        }
        bool trunc = false;
        uint64_t len = size;
        if (size > avail) {
            trunc = true;
            len = avail;
        }
        auto& n = parent.addChild("box", name, {pos, len}, std::min(hdr, len));
        n.label = labelFor(name);
        n.truncated = trunc;
        if (size32 == 1) n.field("largesize", size, {}, ByteRange{pos + 8, 8});
        if (size32 == 0) n.field("size", uint64_t{0}, "0 (extends to end of enclosing space)", ByteRange{pos, 4});
        if (trunc) {
            n.field("declared_size", size, {}, ByteRange{pos, size32 == 1 ? 16u : 4u});
            if (!parent.truncated) {
                if (parentAtEof)
                    addDiag(c, &n, "box-truncated", Severity::Error, std::format("Box '{}' is truncated", name),
                            "The box declares more bytes than the file holds, so the file was cut short "
                            "(an interrupted download, copy or recording). Data past the end is lost and "
                            "players may refuse the file or stop early.",
                            {std::format("declares {} bytes at offset {}, only {} remain", size, pos, avail)});
                else
                    addDiag(c, &n, "box-overrun", Severity::Error,
                            std::format("Box '{}' overruns its parent '{}'", name, parent.name),
                            "A child box claims more bytes than its parent has left. Either size is wrong, so "
                            "readers disagree about where boxes start and may misread the rest of the parent.",
                            {std::format("declares {} bytes at offset {}, parent has {} left", size, pos, avail)});
            }
        }
        if (hdr > len) return;  // uuid header itself cut short
        if (type == cc("uuid")) {
            auto u = src.view(pos + hdr - 16, 16);
            n.field("usertype", hexString(u, 16), {}, ByteRange{pos + hdr - 16, 16});
        }
        const uint64_t payload = pos + hdr, bend = pos + len;
        if (name == "trak") c.handler.clear();
        if (isPureContainer(name, parent.name)) {
            if (bend - payload > c.opt.lazyThreshold) {
                n.expanded = false;
                n.expand = [s = c.src, o = c.opt, h = c.handler, payload, bend, depth](Node& self) {
                    Ctx lc;
                    lc.src = s;
                    lc.opt = o;
                    lc.handler = h;
                    parseChildren(lc, self, payload, bend, depth + 1);
                };
            } else {
                parseChildren(c, n, payload, bend, depth + 1);
            }
        } else {
            decodeBox(c, n, payload, bend, depth);
        }
        pos += len;
        if (trunc) return;
    }
}

namespace {

class IsobmffParser final : public ContainerParser {
public:
    std::string_view id() const override { return "isobmff"; }

    int probe(const ByteSource& src) const override {
        auto b = src.view(0, 16);
        if (b.size() < 8) return 0;
        const uint32_t size = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
        const std::string_view t(reinterpret_cast<const char*>(b.data() + 4), 4);
        if (size != 0 && size != 1 && size < 8) return 0;
        if (size > 8 && size > src.size() && t != "mdat" && t != "moov") {
            // a damaged file still probes, a random 8-byte coincidence should not
            if (t != "ftyp" && t != "styp") return 0;
        }
        if (t == "ftyp" || t == "styp") return 100;
        static constexpr std::array<std::string_view, 9> kStart = {"moov", "mdat", "free", "wide", "skip",
                                                                     "pnot", "moof", "sidx", "junk"};
        for (auto k : kStart)
            if (t == k) return 80;
        return 0;
    }

    void parse(const ByteSource& src, Analysis& out, const Options& opt) const override {
        out.format = "isobmff";
        auto root = std::make_unique<Node>();
        root->kind = "file";
        root->name = "file";
        root->range = {0, src.size()};
        out.root = std::move(root);
        Ctx c;
        c.src = &src;
        c.a = &out;
        c.opt = opt;
        parseChildren(c, *out.root, 0, src.size(), 0);
        buildStreams(src, out, opt);
    }
};

}  // namespace
}  // namespace isobmff

std::unique_ptr<ContainerParser> makeIsobmffParser() { return std::make_unique<isobmff::IsobmffParser>(); }

}  // namespace strata
