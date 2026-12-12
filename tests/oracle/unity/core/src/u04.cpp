#include "core/math.hpp"
namespace { int local04() { return 4; } }
int core_u04() { std::vector<int> v{local04()}; return core_add(v[0], 1); }
