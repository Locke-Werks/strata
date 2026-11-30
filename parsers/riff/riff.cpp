// Placeholder until the riff parser lands; probes as "not this format".
#include "../parsers.hpp"

namespace strata {
namespace {
class RiffParser final : public ContainerParser {
public:
    std::string_view id() const override { return "riff"; }
    int probe(const ByteSource&) const override { return 0; }
    void parse(const ByteSource&, Analysis&, const Options&) const override {}
};
}  // namespace

std::unique_ptr<ContainerParser> makeRiffParser() { return std::make_unique<RiffParser>(); }

}  // namespace strata
