// Placeholder until the flac parser lands; probes as "not this format".
#include "../parsers.hpp"

namespace strata {
namespace {
class FlacParser final : public ContainerParser {
public:
    std::string_view id() const override { return "flac"; }
    int probe(const ByteSource&) const override { return 0; }
    void parse(const ByteSource&, Analysis&, const Options&) const override {}
};
}  // namespace

std::unique_ptr<ContainerParser> makeFlacParser() { return std::make_unique<FlacParser>(); }

}  // namespace strata
