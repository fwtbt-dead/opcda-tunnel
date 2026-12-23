/*
 * Minimal Windows 2000 CRT compatibility shims for the MinGW-w64 runtime.
 *
 * Newer MinGW-w64 CRTs reference a few CRT entry points that did not exist in
 * the Windows 2000 msvcrt.dll.  Keep these implementations local so the final
 * PE files do not import those post-W2K symbols from msvcrt.dll.
 */

#include <windows.h>
#include <errno.h>
#include <stdlib.h>

extern "C" {

/* crt2.o calls _crt_atexit() during startup.  Windows 2000's msvcrt.dll
 * provides atexit()/_onexit() but not the newer _crt_atexit alias. */
int __cdecl _crt_atexit(void (__cdecl *func)(void));
int __cdecl _crt_atexit(void (__cdecl *func)(void))
{
    return atexit(func);
}

static int __cdecl w2k_rand_s_impl(unsigned int *value);

/* libstdc++'s random.o calls rand_s through the standard PE import pointer
 * __imp__rand_s.  Point that slot at our local W2K implementation. */
int (__cdecl *__imp__rand_s)(unsigned int *) __asm__("__imp__rand_s") =
    w2k_rand_s_impl;

typedef BOOLEAN (WINAPI *RtlGenRandomFn)(PVOID, ULONG);

static int __cdecl w2k_rand_s_impl(unsigned int *value)
{
    static RtlGenRandomFn gen_random = 0;
    static int looked_up = 0;

    if (!value) {
        return EINVAL;
    }

    if (!looked_up) {
        HMODULE advapi = LoadLibraryA("advapi32.dll");
        if (advapi) {
            gen_random = (RtlGenRandomFn)(void *)GetProcAddress(
                advapi, "SystemFunction036");
        }
        looked_up = 1;
    }

    if (gen_random && gen_random(value, (ULONG)sizeof(*value))) {
        return 0;
    }

    /* Fallback for the unlikely case SystemFunction036 is unavailable. */
    {
        unsigned int v = (unsigned int)rand();
        v = (v << 16) ^ (unsigned int)rand();
        v ^= (unsigned int)GetTickCount();
        v ^= ((unsigned int)GetCurrentProcessId() << 8);
        v ^= (unsigned int)GetCurrentThreadId();
        if (v == 0) {
            v = 1;
        }
        *value = v;
    }
    return 0;
}

} /* extern "C" */
