#include "core/math.hpp"
namespace { int local10() { return 10; } }
int core_u10() { std::vector<int> v{local10()}; return core_add(v[0], 1); }
