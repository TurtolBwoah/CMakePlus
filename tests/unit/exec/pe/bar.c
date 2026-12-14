__declspec(dllexport) int bar(void) { return 2; }
int __stdcall DllMainCRTStartup(void* a, unsigned b, void* c) { (void)a; (void)b; (void)c; return 1; }
