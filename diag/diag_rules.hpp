// Diagnostics engine: rules that look at a finished Analysis and explain
// issues that matter to a player, an editor or a streaming pipeline.
//
// Node shapes this module relies on (parsers: match these names):
//   ISO BMFF ("isobmff")
//     - top-level boxes are children of Analysis::root, kind "box", names as
//       the four-character type: "ftyp", "moov", "mdat", "moof", "free".
//     - /moov/mvhd field "timescale" (movie timescale).
//     - /moov/trak/edts/elst fields "entry_count", and per entry i
//       "segment_duration[i]", "media_time[i]" (media_time -1, or its
//       32/64-bit unsigned form, marks an empty edit).
//     - sync sample table as a node named "stss" somewhere under the trak.
//     - Stream::node points at the "trak" node.
//   Matroska ("matroska"): top-level "Segment" with a child "Cues".
//   RIFF ("riff"): AVI when formatDetail contains "AVI" or a top-level node
//     has field "form_type" == "AVI "; index nodes named "idx1" or "indx"
//     (searched under every node except "movi").
//   FLAC ("flac"): metadata block nodes named "SEEKTABLE" within three
//     levels of the root.
//   Codec parameters: "fixed_frame_rate_flag" or "fixed_frame_rate" with a
//     true value declares a constant frame rate, as does Stream::frameRate.
//   The search never expands "mdat", "movi" or "Cluster" nodes, so payloads
//   stay untouched on huge files.
#pragma once

#include <string_view>
#include <vector>

#include "strata/bytesource.hpp"
#include "strata/model.hpp"

namespace strata::diag {

struct Rule {
    std::string_view id;
    void (*run)(const ByteSource&, Analysis&);
};

const std::vector<Rule>& rules();

// True when a diagnostic with this id already covers the stream (or the
// node's range), so a parser's own finding is not reported twice.
bool alreadyReported(const Analysis& a, std::string_view id, int stream, const Node* at);

}  // namespace strata::diag
