#include <windows.h>

/*
 * GetThreadId() is available in Windows XP and later only.  MinGW's
 * win32-thread libgcc runtime references the KERNEL32 import directly
 * (__imp__GetThreadId@4), so --wrap cannot redirect that reference.
 *
 * We provide our own __imp__GetThreadId@4 slot backed by a Windows 2000
 * implementation using NtQueryInformationThread(ThreadBasicInformation),
 * which is present in Windows 2000's ntdll.dll.  __wrap_GetThreadId is
 * kept as well so direct calls to GetThreadId() are redirected via
 * -Wl,--wrap=GetThreadId.
 */

typedef struct _W2K_CLIENT_ID {
    HANDLE UniqueProcess;
    HANDLE UniqueThread;
} W2K_CLIENT_ID;

typedef struct _W2K_THREAD_BASIC_INFORMATION {
    LONG ExitStatus;
    PVOID TebBaseAddress;
    W2K_CLIENT_ID ClientId;
    ULONG_PTR AffinityMask;
    LONG Priority;
    LONG BasePriority;
} W2K_THREAD_BASIC_INFORMATION;

typedef LONG (WINAPI *W2K_NtQueryInformationThreadFn)(
    HANDLE, ULONG, PVOID, ULONG, PULONG);

static DWORD w2k_get_thread_id(HANDLE hThread)
{
    if (hThread == NULL) return 0;

    if (hThread == GetCurrentThread() ||
        hThread == (HANDLE)(LONG_PTR)-2) {
        return GetCurrentThreadId();
    }

    {
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        W2K_NtQueryInformationThreadFn query;
        W2K_THREAD_BASIC_INFORMATION info;
        LONG status;

        if (ntdll == NULL) return 0;
        query = (W2K_NtQueryInformationThreadFn)
            GetProcAddress(ntdll, "NtQueryInformationThread");
        if (query == NULL) return 0;

        ZeroMemory(&info, sizeof(info));
        status = query(hThread, 0 /* ThreadBasicInformation */,
                       &info, sizeof(info), NULL);
        if (status < 0) return 0;
        return (DWORD)(DWORD_PTR)info.ClientId.UniqueThread;
    }
}

extern "C" DWORD __wrap_GetThreadId(HANDLE hThread)
{
    return w2k_get_thread_id(hThread);
}

extern "C" DWORD WINAPI w2k_GetThreadId(HANDLE hThread)
{
    return w2k_get_thread_id(hThread);
}

/*
 * Fake the KERNEL32 import pointer used by libgcc's win32 gthread code so
 * it calls our Windows 2000 implementation instead of importing the
 * XP-only KERNEL32!GetThreadId.
 */
__asm__(
    ".section .data\n"
    ".p2align 2\n"
    ".globl __imp__GetThreadId@4\n"
    "__imp__GetThreadId@4:\n"
    "  .long _w2k_GetThreadId@4\n"
    ".text\n"
);
