int elsewhere();
int variable = 3;
extern const int constant;
const int constant = 4;
template <class T> T twice(T x) { return x + x; }
template int twice<int>(int);
inline int inlined(int x) { static int n; return n += x; }
int plain(int x) { return inlined(x) + variable + elsewhere(); }
extern "C" int DATA() { return 1; }  // a .def keyword
__declspec(dllexport) int marked() { return 2; }
static int hidden() { return 5; }
static int (*volatile pointer)() = hidden;
static int initialized = elsewhere();
struct Shape {
    virtual int area();
    virtual ~Shape();
    static int count;
};
int Shape::area() { return pointer() + initialized; }
Shape::~Shape() {}
int Shape::count = 2;
void operator delete(void*, unsigned long long);
