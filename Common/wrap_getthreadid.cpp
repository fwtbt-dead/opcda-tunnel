#include <windows.h>
extern "C" DWORD __wrap_GetThreadId(HANDLE hThread) {
    if (hThread == NULL) return 0;
    if (hThread == GetCurrentThread()) return GetCurrentThreadId();
    return 0;
}
