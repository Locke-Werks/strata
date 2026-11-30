// Report exporters. The JSON shape is a public interface for scripting:
// add keys freely, never rename or remove one without a schema version bump.
#pragma once

#include <string>

#include "strata/model.hpp"

namespace strata {

struct ReportOptions {
    bool includeTree = true;
    bool includeFields = true;
    bool expandLazy = false;   // expand lazy nodes (can be slow on huge files)
    int maxDepth = -1;         // -1 = unlimited
    bool includeSamples = false;  // full per-sample list in JSON (large)
    bool includeCodec = true;     // codec_params in streams
};

inline constexpr int kReportSchemaVersion = 1;

std::string toJson(Analysis& a, const ReportOptions& opt = {});
std::string toText(Analysis& a, const ReportOptions& opt = {});

}  // namespace strata
