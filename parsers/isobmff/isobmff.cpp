// Placeholder until the isobmff parser lands; probes as "not this format".
#include "../parsers.hpp"

namespace strata {
namespace {
class IsobmffParser final : public ContainerParser {
public:
    std::string_view id() const override { return "isobmff"; }
    int probe(const ByteSource&) const override { return 0; }
    void parse(const ByteSource&, Analysis&, const Options&) const override {}
};
}  // namespace

std::unique_ptr<ContainerParser> makeIsobmffParser() { return std::make_unique<IsobmffParser>(); }

}  // namespace strata
