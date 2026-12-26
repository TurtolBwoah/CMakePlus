#include <cstdio>
#include "gfx/api.hpp"
#include "core_config.h"
import gfx.canvas;
import core.shape;
int main() { std::printf("%d %d %d %d %d\n", gfx_value(), CORE_CONFIG, canvas_area(3), shape_sum(2), shape_config()); }
