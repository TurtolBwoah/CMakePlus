static int hidden() { return 1; }
namespace { int (*volatile pointer)() = hidden; }
