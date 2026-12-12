#include <render/canvas.h>

#include "format.h"

namespace render {

std::string describe(mathlib::Vec2 p) {
    return "(" + detail::number(p.x) + ", " + detail::number(p.y) + ") |" +
           detail::number(mathlib::length(p)) + "|";
}

}  // namespace render
