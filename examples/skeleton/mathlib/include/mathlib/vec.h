#pragma once

namespace mathlib {

struct Vec2 {
    double x = 0;
    double y = 0;
};

inline Vec2 operator+(Vec2 a, Vec2 b) { return {a.x + b.x, a.y + b.y}; }

double length(Vec2 v);

}  // namespace mathlib
