// Track role inference: rules and the merge policy that combines them.
//
// Inputs this module reads from parsers (match these when filling Streams):
//   - Declared flags on Stream (isDefault, isForced, commentary,
//     hearingImpaired, visualImpaired, isEnabled, original).
//   - Stream::handler / codecTag "tmcd" for timecode, "chap" for chapters.
//   - Stream::refs: type "tmcd" from a video to its timecode track, type
//     "vdep" from a Dolby Vision enhancement layer to its base layer.
//   - Dolby Vision layer also accepted from codecParams field "dv_layer" or
//     tags["dv_layer"] with value "el"/"EL".
//   - Attachments: StreamKind::Attachment, file name in tags["filename"]
//     (falls back to Stream::name), MIME type in tags["mimetype"] (falls back
//     to codecTag).
//   - ASS/SSA subtitles: codec "ass" or "ssa", script header (with the
//     [V4+ Styles] section) in Stream::codecConfig.
//   - Sample counts from Stream::samples or Stream::sampleCount.
#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "strata/bytesource.hpp"
#include "strata/model.hpp"

namespace strata::infer {

class Rule {
public:
    virtual ~Rule() = default;
    [[nodiscard]] virtual std::string_view id() const = 0;
    // Returns candidate roles with evidence; the merge decides what survives.
    [[nodiscard]] virtual std::vector<Role> apply(const ByteSource& src, const Analysis& a) const = 0;
};

std::vector<std::unique_ptr<Rule>> makeRules();

// Merge policy:
//  - a declared role suppresses inferred roles of the same kind, and of any
//    kind in the same exclusive group, on that stream (groups: forced/full
//    subtitles; main video/alternate angle/thumbnail/enhancement layer; main
//    audio/commentary/dub/audio description);
//  - duplicate roles of the same kind and tier fold into one, keeping the
//    highest confidence and every distinct piece of evidence;
//  - an Unknown role survives only on a stream that has no other role.
std::vector<Role> mergeRoles(std::vector<Role> candidates);

}  // namespace strata::infer
