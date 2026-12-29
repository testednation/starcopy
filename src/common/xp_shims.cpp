// Windows XP SP3+ static runtime import thunk:
// Resolves libwinpthread's __imp__GetTickCount64@0 reference dynamically at runtime
// (using kernel32!GetTickCount64 on Vista+ and monotonic GetTickCount() on Windows XP SP3)
// so StarCopy-xp.exe and StarCopyXpHook.dll have ZERO Vista+ PE imports.
#if defined(STARCOPY_XP) && defined(_M_IX86) || (defined(STARCOPY_XP) && defined(__i386__))
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace {

using FnGetTickCount64 = ULONGLONG(WINAPI*)();

ULONGLONG WINAPI starcopy_xp_GetTickCount64() {
    static FnGetTickCount64 fn = []() -> FnGetTickCount64 {
        HMODULE h = GetModuleHandleW(L"kernel32.dll");
        return h ? reinterpret_cast<FnGetTickCount64>(reinterpret_cast<void*>(GetProcAddress(h, "GetTickCount64"))) : nullptr;
    }();
    if (fn) return fn();

    // Monotonic 64-bit wrap-safe fallback on Windows XP SP3
    static CRITICAL_SECTION cs;
    static LONG cs_init = 0;
    static DWORD last_lo = 0;
    static ULONGLONG high_part = 0;
    if (InterlockedCompareExchange(&cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&cs);
        InterlockedExchange(&cs_init, 2);
    }
    while (InterlockedCompareExchange(&cs_init, 2, 2) != 2) {
        Sleep(0);
    }
    EnterCriticalSection(&cs);
    DWORD now = GetTickCount();
    if (now < last_lo) high_part += (1ULL << 32);
    last_lo = now;
    ULONGLONG result = high_part | static_cast<ULONGLONG>(now);
    LeaveCriticalSection(&cs);
    return result;
}

} // namespace

extern "C" {
__attribute__((used)) void* _imp__GetTickCount64_xp_ptr asm("__imp__GetTickCount64@0") =
    reinterpret_cast<void*>(&starcopy_xp_GetTickCount64);
}
#endif
