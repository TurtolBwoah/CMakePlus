#include <render/canvas.h>

#include <cstdio>

int main() {
    const mathlib::Vec2 p = mathlib::Vec2{1, 1} + mathlib::Vec2{2, 3};
    std::printf("skeleton: %s\n", render::describe(p).c_str());
    return 0;
}
