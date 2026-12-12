#include "core/math.hpp"
namespace { int local16() { return 16; } }
int core_u16() { std::vector<int> v{local16()}; return core_add(v[0], 1); }
