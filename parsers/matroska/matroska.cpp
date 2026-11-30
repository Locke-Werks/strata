// Placeholder until the matroska parser lands; probes as "not this format".
#include "../parsers.hpp"

namespace strata {
namespace {
class MatroskaParser final : public ContainerParser {
public:
    std::string_view id() const override { return "matroska"; }
    int probe(const ByteSource&) const override { return 0; }
    void parse(const ByteSource&, Analysis&, const Options&) const override {}
};
}  // namespace

std::unique_ptr<ContainerParser> makeMatroskaParser() { return std::make_unique<MatroskaParser>(); }

}  // namespace strata
