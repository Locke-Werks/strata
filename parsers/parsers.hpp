// One factory per container parser. Each lives in its own subdirectory and
// owns nothing outside it.
#pragma once

#include <memory>

#include "strata/pipeline.hpp"

namespace strata {

std::unique_ptr<ContainerParser> makeIsobmffParser();   // parsers/isobmff
std::unique_ptr<ContainerParser> makeMatroskaParser();  // parsers/matroska
std::unique_ptr<ContainerParser> makeMpegtsParser();    // parsers/mpegts
std::unique_ptr<ContainerParser> makeRiffParser();      // parsers/riff
std::unique_ptr<ContainerParser> makeFlacParser();      // parsers/flac

}  // namespace strata
