template <class T> struct Box { T v; T get() const { return v; } T twice() const { return get() + get(); } };
static int local(int x) { return Box<int>{x}.twice(); }
int global(int x) { return local(x); }
inline int counter() { static int n; return ++n; }
int count() { return counter(); }
