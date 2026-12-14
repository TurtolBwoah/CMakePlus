#include "core/math.hpp"
namespace { int local01() { return 1; } }
int core_u01() { std::vector<int> v{local01()}; return core_add(v[0], 1); }
