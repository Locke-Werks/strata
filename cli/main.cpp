#include <cstdio>
#include <exception>

#include "strata/pipeline.hpp"
#include "strata/report.hpp"

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fputs("usage: strata <file>\n", stderr);
        return 2;
    }
    try {
        auto s = strata::analyzeFile(argv[1]);
        std::fputs(strata::toJson(s->analysis).c_str(), stdout);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "strata: %s\n", e.what());
        return 1;
    }
}
