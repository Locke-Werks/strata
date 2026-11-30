#include "parsers.hpp"

namespace strata {

ParserList makeParsers() {
    ParserList list;
    list.push_back(makeIsobmffParser());
    list.push_back(makeMatroskaParser());
    list.push_back(makeMpegtsParser());
    list.push_back(makeRiffParser());
    list.push_back(makeFlacParser());
    return list;
}

}  // namespace strata
