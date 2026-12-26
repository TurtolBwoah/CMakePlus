export module gfx.canvas;
import core.shape;
export inline int canvas_area(int w) {
    Shape s{w};
    return twice(s.area());
}
