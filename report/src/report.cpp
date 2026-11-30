// Placeholder until the exporters land.
#include "strata/report.hpp"

namespace strata {
std::string toJson(Analysis&, const ReportOptions&) { return "{}"; }
std::string toText(Analysis&, const ReportOptions&) { return {}; }
}  // namespace strata
