// The analysis pipeline shared by the GUI and the CLI:
//   probe -> container parse -> codec enrich -> role inference -> diagnostics.
// Each stage lives in its own module and registers through the functions
// below, so modules never include each other.
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "strata/bytesource.hpp"
#include "strata/model.hpp"

namespace strata {

struct Options {
    bool frameIndex = true;   // build per-sample index (needed for VFR/GOP checks)
    bool decodeCodec = true;  // run the libav codec bridge
    uint64_t lazyThreshold = 64 * 1024 * 1024;  // payloads above this stay lazy
};

class ContainerParser {
public:
    virtual ~ContainerParser() = default;
    [[nodiscard]] virtual std::string_view id() const = 0;  // "isobmff"
    // 0 = not this format, 100 = certain. Look only at the first few KB.
    [[nodiscard]] virtual int probe(const ByteSource& src) const = 0;
    // Builds analysis.root and analysis.streams; may add structural
    // diagnostics found while parsing (truncation, bad sizes). Must not throw
    // on malformed input.
    virtual void parse(const ByteSource& src, Analysis& out, const Options& opt) const = 0;
};

using ParserList = std::vector<std::unique_ptr<ContainerParser>>;

// Implemented by the respective modules, one definition each, so modules stay
// decoupled and the core links them by name only.
ParserList makeParsers();                                        // parsers/
void enrichCodecs(const ByteSource& src, Analysis& a, const Options& opt);  // codec/
void inferRoles(const ByteSource& src, Analysis& a);             // infer/
void runDiagnostics(const ByteSource& src, Analysis& a);         // diag/

// A live analysis: owns the mapping so lazy nodes can expand later.
struct Session {
    std::unique_ptr<ByteSource> source;
    Analysis analysis;
};

// Opens and analyzes a file. Throws std::runtime_error only for I/O failure
// or an unrecognised format; a damaged file of a known format still returns,
// with diagnostics.
std::unique_ptr<Session> analyzeFile(const std::string& utf8Path, const Options& opt = {});
void analyze(std::unique_ptr<ByteSource> src, Session& s, const Options& opt);

// Deepest node whose range contains `offset` (expanding lazily as needed).
Node* nodeAt(Node& root, uint64_t offset);

}  // namespace strata
