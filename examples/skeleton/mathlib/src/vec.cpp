#include <mathlib/vec.h>

#include <cmath>

namespace mathlib {

double length(Vec2 v) { return std::sqrt(v.x * v.x + v.y * v.y); }

}  // namespace mathlib
