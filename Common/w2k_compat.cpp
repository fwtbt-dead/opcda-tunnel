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

/* crt2.o/crtexewin.c call _crt_atexit() during startup.  Windows 2000's
 * msvcrt.dll has atexit()/_onexit() but not the newer _crt_atexit alias.
 *
 * Do not call atexit() from here: MinGW-w64's headers/import library alias
 * atexit to _crt_atexit, which would turn this function into an infinite
 * jmp loop.  Resolve the real msvcrt.dll export dynamically instead. */
int __cdecl _crt_atexit(void (__cdecl *func)(void));
int __cdecl _crt_atexit(void (__cdecl *func)(void))
{
    typedef int (__cdecl *AtexitFn)(void (__cdecl *)(void));
    typedef void *(__cdecl *OnexitFn)(void (__cdecl *)(void));

    HMODULE msvcrt = GetModuleHandleA("msvcrt.dll");
    if (msvcrt == NULL || func == NULL) {
        return -1;
    }

    /* Disabled: calling msvcrt's atexit through GetProcAddress recurses on
     * newer MinGW-w64 (0xC0000005 in atexit during CRT init).  We do
     * explicit cleanup in main(), so dropping exit handlers is safe. */
    (void)0;
    {
        OnexitFn onexit_fn = (OnexitFn)(void *)GetProcAddress(msvcrt, "_onexit");
        if (onexit_fn != NULL) {
            return onexit_fn(func) != NULL ? 0 : -1;
        }
    }
    return -1;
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
