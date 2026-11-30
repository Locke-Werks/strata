#include "demo.hpp"

#include <algorithm>
#include <filesystem>
#include <format>

using namespace strata;

std::unique_ptr<Session> buildDemoSession(const std::string& utf8Path) {
    auto s = std::make_unique<Session>();
    s->source = ByteSource::openFile(utf8Path);
    const ByteSource& src = *s->source;
    const uint64_t size = src.size();
    Analysis& a = s->analysis;
    a.path = utf8Path;
    a.fileSize = size;
    a.format = "demo";
    a.formatDetail = "Synthetic demo analysis";

    a.root = std::make_unique<Node>();
    Node& root = *a.root;
    root.kind = "file";
    const auto base = std::filesystem::path(std::u8string(utf8Path.begin(), utf8Path.end())).filename().u8string();
    root.name.assign(base.begin(), base.end());
    root.label = "Demo";
    root.range = {0, size};

    const uint64_t hdrLen = std::min<uint64_t>(32, size);
    Node& hdr = root.addChild("box", "head", {0, hdrLen}, std::min<uint64_t>(8, hdrLen));
    hdr.label = "Demo Header";
    {
        Reader r(src, hdr.range);
        const uint32_t sz = r.u32be();
        hdr.field("size", uint64_t{sz}, {}, ByteRange{0, 4}).note = "first four bytes, big-endian";
        const std::string cc = r.fourcc();
        hdr.field("type", cc, cc, ByteRange{4, 4});
        if (hdrLen >= 16) hdr.field("u64@8", r.u64be(), {}, ByteRange{8, 8});
        hdr.field("ok", r.ok());
    }

    if (size > hdrLen) {
        const uint64_t rest = size - hdrLen;
        const uint64_t chunks = std::min<uint64_t>(6, rest);
        const uint64_t each = rest / chunks;
        uint64_t off = hdrLen;
        for (uint64_t i = 0; i < chunks; ++i) {
            const uint64_t len = (i + 1 == chunks) ? size - off : each;
            Node& c = root.addChild("chunk", std::format("chunk{}", i), {off, len}, std::min<uint64_t>(8, len));
            c.field("index", static_cast<int64_t>(i));
            c.field("length", len, std::format("{} bytes", len), ByteRange{off, std::min<uint64_t>(4, len)});
            if (i == 1) {
                Diagnostic d;
                d.id = "demo-warning";
                d.severity = Severity::Warning;
                d.title = "Demo warning on chunk1";
                d.explanation = "Shows how a diagnostic attaches to a node and jumps the views to it.";
                d.evidence = {std::format("chunk1 starts at 0x{:X}", off)};
                a.addDiagnostic(std::move(d), &c);
            }
            if (i == chunks - 1 && len >= 16) {
                // Lazy children, parsed only when the tree opens this node.
                c.expanded = false;
                c.label = "Lazy group";
                c.expand = [len, off](Node& n) {
                    const uint64_t parts = std::min<uint64_t>(16, len / 4);
                    const uint64_t step = len / parts;
                    for (uint64_t k = 0; k < parts; ++k) {
                        const uint64_t po = off + k * step;
                        const uint64_t pl = (k + 1 == parts) ? off + len - po : step;
                        Node& p = n.addChild("packet", std::format("pkt{}", k), {po, pl}, std::min<uint64_t>(2, pl));
                        p.field("k", k);
                    }
                };
            }
            off += len;
        }
    }

    Diagnostic e;
    e.id = "demo-error";
    e.severity = Severity::Error;
    e.title = "Demo error with a byte range";
    e.explanation = "Has a range but no node, so the jump goes through nodeAt.";
    e.evidence = {"range covers bytes 4..8"};
    e.range = ByteRange{4, std::min<uint64_t>(4, size > 4 ? size - 4 : 0)};
    a.addDiagnostic(std::move(e));

    Stream v;
    v.index = 0;
    v.id = 1;
    v.kind = StreamKind::Video;
    v.codec = "h264";
    v.codecTag = "avc1";
    v.language = "und";
    v.width = 1920;
    v.height = 1080;
    v.frameRate = 23.976;
    v.isDefault = true;
    v.node = &hdr;
    v.codecParams.push_back(Field{"profile", std::string("High"), "High", std::nullopt, {}});
    v.codecParams.push_back(Field{"level", int64_t{41}, "4.1", std::nullopt, {}});
    a.streams.push_back(std::move(v));

    Stream au;
    au.index = 1;
    au.id = 2;
    au.kind = StreamKind::Audio;
    au.codec = "aac";
    au.codecTag = "mp4a";
    au.language = "eng";
    au.name = "Director commentary";
    au.sampleRate = 48000;
    au.channels = 2;
    a.streams.push_back(std::move(au));

    a.roles.push_back(Role{0, RoleKind::MainVideo, RoleTier::Declared, 1.0, "default-flag", {"default flag set"}});
    a.roles.push_back(Role{1, RoleKind::Commentary, RoleTier::Inferred, 0.7, "name-keyword",
                           {"track name contains \"commentary\"", "second audio track in the same language"}});
    return s;
}
