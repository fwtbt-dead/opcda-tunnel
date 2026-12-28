/* compat/w2k/msvcrt_assert_stub.c
 *
 * MinGW-w64 16.x libmingwex.a pulls in _assert.o, which references
 * __imp____msvcrt_assert — a dllimport slot that does not exist in the
 * Windows 2000/XP msvcrt.dll export set.  TunnelClient never calls assert(),
 * so provide a local no-op plus its import-address slot so the link succeeds
 * without importing anything post-Windows-2000 from msvcrt.
 *
 * The assembler label pins the exact object symbol __imp____msvcrt_assert so
 * it satisfies the reference emitted by libmingwex's _assert.o.
 */
/* Match the real msvcrt _msvcrt_assert signature so the stack stays balanced
 * even if an assert fires with arguments (expr, file, line). */
extern "C" void __cdecl _msvcrt_assert_stub(const char* expr, const char* file,
                                            unsigned line)
{
    (void)expr; (void)file; (void)line;
}

extern "C" void *msvcrt_assert_imp __asm__("__imp____msvcrt_assert")
    = (void *)&_msvcrt_assert_stub;
