__declspec(dllimport) int bar(void);
__declspec(dllexport) int foo(void) { return bar() + 1; }
int __stdcall DllMainCRTStartup(void* a, unsigned b, void* c) { (void)a; (void)b; (void)c; return 1; }
