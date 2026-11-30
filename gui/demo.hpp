#pragma once

#include <memory>
#include <string>

#include "strata/pipeline.hpp"

// Synthetic analysis over any file, independent of the container parsers:
// a fixed tree of header/payload nodes, one lazy group, two streams, a
// declared and an inferred role, and diagnostics. Exists so the tree, hex and
// tab linking can be exercised while parsers are still being written.
std::unique_ptr<strata::Session> buildDemoSession(const std::string& utf8Path);
