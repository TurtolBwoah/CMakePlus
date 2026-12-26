module;
#include "core/math.hpp"
#include "core_config.h"
export module core.shape;
export import :detail;
export struct Shape {
    int w;
    int area() const { return core_add(w * w, 0); }  // body
};
export int shape_config() { return CORE_CONFIG; }
export int shape_sum(int a);
