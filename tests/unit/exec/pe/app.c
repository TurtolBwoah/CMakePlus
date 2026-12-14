__declspec(dllimport) int foo(void);
__declspec(dllimport) int __stdcall GetTickCount(void);
int mainCRTStartup(void) { return foo() + (int)GetTickCount(); }
