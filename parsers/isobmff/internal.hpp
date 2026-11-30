// Shared pieces of the ISO BMFF / QuickTime parser. Private to parsers/isobmff.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "strata/bytesource.hpp"
#include "strata/model.hpp"
#include "strata/pipeline.hpp"

namespace strata::isobmff {

// Parse context. `a` is null when a lazily expanded node is being filled
// after parse() returned: the Analysis may have moved by then, so lazy work
// marks nodes truncated but cannot file diagnostics.
struct Ctx {
    const ByteSource* src = nullptr;
    Analysis* a = nullptr;
    Options opt;
    std::string handler;  // hdlr type of the trak being parsed, for stsd
    uint64_t boxBudget = 4'000'000;
};

// Four-character code as text. 0xA9 maps to the copyright sign so iTunes and
// QuickTime keys ("\xa9nam") read the way every tool prints them.
std::string fourccText(uint32_t v);

// Parses boxes in [start, end) as children of `parent`.
void parseChildren(Ctx& c, Node& parent, uint64_t start, uint64_t end, int depth);

// Decodes the payload of a known box into fields, and parses children for
// boxes whose payload mixes fields with nested boxes (sample entries, stsd,
// meta, dref). `payload` is the byte offset just after the box header.
void decodeBox(Ctx& c, Node& n, uint64_t payload, uint64_t end, int depth);

// True for boxes whose payload is nothing but child boxes.
bool isPureContainer(std::string_view type, std::string_view parentType);

void addDiag(Ctx& c, Node* at, std::string id, Severity sev, std::string title, std::string explanation,
             std::vector<std::string> evidence = {}, int stream = -1);

// Builds Analysis::streams, tags, duration and formatDetail from the tree.
void buildStreams(const ByteSource& src, Analysis& a, const Options& opt);

// Field accessors used by the stream builder.
uint64_t fieldU(const Node* n, std::string_view name, uint64_t def = 0);
int64_t fieldS(const Node* n, std::string_view name, int64_t def = 0);
std::string fieldStr(const Node* n, std::string_view name);

}  // namespace strata::isobmff
