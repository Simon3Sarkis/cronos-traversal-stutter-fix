// ============================================================================
//  proxy.cpp - Glidepath loads as version.dll
// ----------------------------------------------------------------------------
//  Nearly every Unreal Engine game imports version.dll, and Windows looks in
//  the game's folder before System32 for it (it is not a KnownDLL), so a
//  version.dll beside the game's exe is loaded at startup with no ASI loader.
//
//  Every export of Windows' own version.dll is passed through to it. The
//  real DLL is loaded on the first call (never under the loader lock).
//
//  The pass-through takes eight integer/pointer arguments and returns one:
//  in the x64 calling convention that forwards any of these functions
//  unchanged (none takes floating-point arguments; extra slots are ignored).
//
//  Glidepath's own code calls GetFileVersionInfoSizeA / GetFileVersionInfoA /
//  VerQueryValueA through GP_* below, because linking version.lib would make
//  this DLL import itself.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef ULONG_PTR (WINAPI* PassFn)(ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR,
                                   ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR);

static HMODULE RealVersion()
{
    static HMODULE s_real = NULL;
    HMODULE m = (HMODULE)InterlockedCompareExchangePointer((PVOID*)&s_real, NULL, NULL);
    if (m) return m;
    wchar_t path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n > MAX_PATH - 14) return NULL;
    lstrcatW(path, L"\\version.dll");
    m = LoadLibraryW(path);
    if (m) InterlockedExchangePointer((PVOID*)&s_real, m);
    return m;
}

static PassFn Real(const char* name, PassFn* cache)
{
    PassFn f = (PassFn)InterlockedCompareExchangePointer((PVOID*)cache, NULL, NULL);
    if (f) return f;
    HMODULE m = RealVersion();
    f = m ? (PassFn)GetProcAddress(m, name) : NULL;
    if (f) InterlockedExchangePointer((PVOID*)cache, (PVOID)f);
    return f;
}

#define PASS(name)                                                                              \
    extern "C" ULONG_PTR WINAPI GPX_##name(ULONG_PTR a, ULONG_PTR b, ULONG_PTR c, ULONG_PTR d,  \
                                           ULONG_PTR e, ULONG_PTR f, ULONG_PTR g, ULONG_PTR h)  \
    {                                                                                           \
        static PassFn s_fn = NULL;                                                              \
        PassFn fn = Real(#name, &s_fn);                                                         \
        if (!fn) { SetLastError(ERROR_PROC_NOT_FOUND); return 0; }                              \
        return fn(a, b, c, d, e, f, g, h);                                                      \
    }

PASS(GetFileVersionInfoA)
PASS(GetFileVersionInfoByHandle)
PASS(GetFileVersionInfoExA)
PASS(GetFileVersionInfoExW)
PASS(GetFileVersionInfoSizeA)
PASS(GetFileVersionInfoSizeExA)
PASS(GetFileVersionInfoSizeExW)
PASS(GetFileVersionInfoSizeW)
PASS(GetFileVersionInfoW)
PASS(VerFindFileA)
PASS(VerFindFileW)
PASS(VerInstallFileA)
PASS(VerInstallFileW)
PASS(VerLanguageNameA)
PASS(VerLanguageNameW)
PASS(VerQueryValueA)
PASS(VerQueryValueW)

// Typed entry points for Glidepath's own use (see glidepath.cpp).
extern "C" DWORD GP_GetFileVersionInfoSizeA(LPCSTR file, LPDWORD handle)
{
    return (DWORD)GPX_GetFileVersionInfoSizeA((ULONG_PTR)file, (ULONG_PTR)handle, 0, 0, 0, 0, 0, 0);
}
extern "C" BOOL GP_GetFileVersionInfoA(LPCSTR file, DWORD handle, DWORD len, LPVOID data)
{
    return (BOOL)GPX_GetFileVersionInfoA((ULONG_PTR)file, handle, len, (ULONG_PTR)data, 0, 0, 0, 0);
}
extern "C" BOOL GP_VerQueryValueA(LPCVOID block, LPCSTR sub, LPVOID* buf, PUINT len)
{
    return (BOOL)GPX_VerQueryValueA((ULONG_PTR)block, (ULONG_PTR)sub, (ULONG_PTR)buf, (ULONG_PTR)len, 0, 0, 0, 0);
}
