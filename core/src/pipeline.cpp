#include "strata/pipeline.hpp"

#include <stdexcept>

namespace strata {

void analyze(std::unique_ptr<ByteSource> src, Session& s, const Options& opt) {
    s.source = std::move(src);
    auto& a = s.analysis;
    a.fileSize = s.source->size();

    static const ParserList parsers = makeParsers();
    const ContainerParser* best = nullptr;
    int bestScore = 0;
    for (const auto& p : parsers) {
        int score = p->probe(*s.source);
        if (score > bestScore) {
            bestScore = score;
            best = p.get();
        }
    }
    if (!best) throw std::runtime_error("unrecognised container format");

    a.format = std::string(best->id());
    best->parse(*s.source, a, opt);
    if (!a.root) {
        a.root = std::make_unique<Node>();
        a.root->kind = "file";
        a.root->name = "file";
        a.root->range = {0, a.fileSize};
    }
    for (size_t i = 0; i < a.streams.size(); ++i) a.streams[i].index = static_cast<int>(i);

    if (opt.decodeCodec) enrichCodecs(*s.source, a, opt);
    inferRoles(*s.source, a);
    runDiagnostics(*s.source, a);
}

std::unique_ptr<Session> analyzeFile(const std::string& path, const Options& opt) {
    auto s = std::make_unique<Session>();
    s->analysis.path = path;
    analyze(ByteSource::openFile(path), *s, opt);
    return s;
}

Node* nodeAt(Node& root, uint64_t offset) {
    if (!root.range.contains(offset)) return nullptr;
    Node* cur = &root;
    for (;;) {
        cur->ensureExpanded();
        Node* next = nullptr;
        for (auto& c : cur->children)
            if (c->range.contains(offset)) {
                next = c.get();
                break;
            }
        if (!next) return cur;
        cur = next;
    }
}

}  // namespace strata
