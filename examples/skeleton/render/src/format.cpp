#include "format.h"

#include <format>

namespace render::detail {

std::string number(double v) { return std::format("{}", v); }

}  // namespace render::detail
