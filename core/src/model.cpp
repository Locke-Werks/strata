#include "strata/model.hpp"

#include <cstdio>
#include <format>

namespace strata {

Node& Node::add(std::unique_ptr<Node> child) {
    child->parent = this;
    children.push_back(std::move(child));
    return *children.back();
}

Node& Node::addChild(std::string k, std::string n, ByteRange r, uint64_t header) {
    auto c = std::make_unique<Node>();
    c->kind = std::move(k);
    c->name = std::move(n);
    c->range = r;
    c->headerSize = header;
    return add(std::move(c));
}

Field& Node::field(std::string n, FieldValue v, std::string display, std::optional<ByteRange> r) {
    if (display.empty()) display = displayOf(v);
    fields.push_back(Field{std::move(n), std::move(v), std::move(display), r, {}});
    return fields.back();
}

const Field* Node::findField(std::string_view n) const {
    for (const auto& f : fields)
        if (f.name == n) return &f;
    return nullptr;
}

Node* Node::findChild(std::string_view n) {
    ensureExpanded();
    for (auto& c : children)
        if (c->name == n) return c.get();
    return nullptr;
}

const Node* Node::findChild(std::string_view n) const {
    return const_cast<Node*>(this)->findChild(n);
}

void Node::ensureExpanded() {
    if (expanded) return;
    expanded = true;  // set first so a re-entrant call cannot loop
    if (expand) {
        auto fn = std::move(expand);
        expand = nullptr;
        fn(*this);
        for (auto& c : children) c->parent = this;
    }
}

std::string Node::path() const {
    if (!parent) return "";
    int sameBefore = 0, same = 0;
    for (const auto& s : parent->children) {
        if (s->name != name) continue;
        if (s.get() == this) sameBefore = same;
        ++same;
    }
    std::string seg = "/" + name;
    if (same > 1) seg += std::format("[{}]", sameBefore);
    return parent->path() + seg;
}

int Analysis::addDiagnostic(Diagnostic d, Node* at) {
    if (at && !d.range) d.range = at->range;
    diagnostics.push_back(std::move(d));
    int idx = static_cast<int>(diagnostics.size()) - 1;
    if (at) at->diagnostics.push_back(idx);
    return idx;
}

const char* toString(StreamKind k) {
    switch (k) {
        case StreamKind::Video: return "video";
        case StreamKind::Audio: return "audio";
        case StreamKind::Subtitle: return "subtitle";
        case StreamKind::Data: return "data";
        case StreamKind::Timecode: return "timecode";
        case StreamKind::Chapters: return "chapters";
        case StreamKind::Attachment: return "attachment";
        case StreamKind::Metadata: return "metadata";
        case StreamKind::Unknown: break;
    }
    return "unknown";
}

const char* toString(RoleKind k) {
    switch (k) {
        case RoleKind::MainVideo: return "main-video";
        case RoleKind::AlternateAngle: return "alternate-angle";
        case RoleKind::Commentary: return "commentary";
        case RoleKind::AudioDescription: return "audio-description";
        case RoleKind::MainAudio: return "main-audio";
        case RoleKind::Dub: return "dub";
        case RoleKind::ForcedSubtitles: return "forced-subtitles";
        case RoleKind::FullSubtitles: return "full-subtitles";
        case RoleKind::SDH: return "sdh-subtitles";
        case RoleKind::Timecode: return "timecode";
        case RoleKind::Chapters: return "chapters";
        case RoleKind::AttachedFont: return "attached-font";
        case RoleKind::EnhancementLayer: return "enhancement-layer";
        case RoleKind::Thumbnail: return "thumbnail";
        case RoleKind::Unknown: break;
    }
    return "unknown";
}

const char* toString(RoleTier t) { return t == RoleTier::Declared ? "declared" : "inferred"; }

const char* toString(Severity s) {
    switch (s) {
        case Severity::Info: return "info";
        case Severity::Warning: return "warning";
        case Severity::Error: return "error";
    }
    return "info";
}

std::string displayOf(const FieldValue& v) {
    struct V {
        std::string operator()(std::monostate) const { return ""; }
        std::string operator()(bool b) const { return b ? "true" : "false"; }
        std::string operator()(int64_t i) const { return std::to_string(i); }
        std::string operator()(uint64_t u) const { return std::to_string(u); }
        std::string operator()(double d) const { return std::format("{:g}", d); }
        std::string operator()(const std::string& s) const { return s; }
    };
    return std::visit(V{}, v);
}

}  // namespace strata
