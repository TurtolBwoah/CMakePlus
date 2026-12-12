#pragma once

#include <mathlib/vec.h>
#include <render/api.h>

#include <string>

namespace render {

// Describes a point for display, e.g. "(3, 4) |5|".
RENDER_API std::string describe(mathlib::Vec2 p);

}  // namespace render
