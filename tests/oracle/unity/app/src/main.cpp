#include <cstdio>
#include "gfx/api.hpp"
#include "core_config.h"
int main() { std::printf("%d %d\n", gfx_value(), CORE_CONFIG); }
