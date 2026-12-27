#include <geometry/area.h>
#include <text/describe.h>

std::string describe(int width, int height) { return "area " + std::to_string(area(width, height)); }
