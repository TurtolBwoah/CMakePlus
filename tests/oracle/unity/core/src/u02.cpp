#include "core/math.hpp"
namespace { int local02() { return 2; } }
int core_u02() { std::vector<int> v{local02()}; return core_add(v[0], 1); }
