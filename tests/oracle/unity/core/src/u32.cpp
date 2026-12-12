#include "core/math.hpp"
namespace { int local32() { return 32; } }
int core_u32() { std::vector<int> v{local32()}; return core_add(v[0], 1); }
