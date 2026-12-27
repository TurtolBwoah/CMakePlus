#include <text/describe.h>

#include <cstdio>

int main() {
    std::printf("%s from shapes %s: %s", GREETING, VERSION, describe(3, 4).c_str());
#ifdef COLOR
    std::printf(", in color");
#endif
#ifdef SHIPPING
    std::printf(", for release");
#endif
    std::printf("\n");
}
