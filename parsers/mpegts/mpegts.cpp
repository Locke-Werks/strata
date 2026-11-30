// Placeholder until the mpegts parser lands; probes as "not this format".
#include "../parsers.hpp"

namespace strata {
namespace {
class MpegtsParser final : public ContainerParser {
public:
    std::string_view id() const override { return "mpegts"; }
    int probe(const ByteSource&) const override { return 0; }
    void parse(const ByteSource&, Analysis&, const Options&) const override {}
};
}  // namespace

std::unique_ptr<ContainerParser> makeMpegtsParser() { return std::make_unique<MpegtsParser>(); }

}  // namespace strata
