// ============================================================================
//  display.cpp - GLIDEPATH 0.4.1: display mode cache
// ----------------------------------------------------------------------------
//  Some games (Cronos: The New Dawn) ask Windows for the monitor's whole list
//  of display modes again and again on the game thread while a new area loads:
//  EnumDisplaySettings / EnumDisplayDevices, each a slow trip into the kernel.
//  The hitch recorder showed ~100 ms of one in-play hitch and about 2 s of a
//  loading screen spent there.
//
//  The answers only change when a monitor or its mode changes, so they are
//  kept: the first call for a (device, mode number, flags) goes to Windows,
//  later ones are answered from memory. Everything is forgotten when Windows
//  announces a display change (WM_DISPLAYCHANGE / WM_DEVICECHANGE /
//  WM_SETTINGCHANGE, seen by a hidden window on a thread of its own). The
//  current and registry modes are also kept for only 500 ms.
//
//  glidepath.ini:  [Fix] CacheDisplayModes = 1   (read at launch; 0 = off)
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbt.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <map>
#include <tuple>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log;
#define DLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)
bool GpHookCode(void* target, void* detour, void** orig);   // glidepath.cpp

typedef std::tuple<std::wstring, DWORD, DWORD> Key;   // device, number, flags
struct ModeEntry { DEVMODEW dm; BOOL ok; ULONGLONG at; };
struct DevEntry  { DISPLAY_DEVICEW dd; BOOL ok; };

static SRWLOCK s_lock = SRWLOCK_INIT;
static std::map<Key, ModeEntry> s_modes;
static std::map<Key, DevEntry>  s_devs;
static volatile LONG s_calls, s_hits, s_cleared;
static const ULONGLONG CURRENT_TTL_MS = 500;

typedef BOOL (WINAPI* PFN_EnumSettingsW)(LPCWSTR, DWORD, DEVMODEW*);
typedef BOOL (WINAPI* PFN_EnumSettingsExW)(LPCWSTR, DWORD, DEVMODEW*, DWORD);
typedef BOOL (WINAPI* PFN_EnumDevicesW)(LPCWSTR, DWORD, DISPLAY_DEVICEW*, DWORD);
static PFN_EnumSettingsW   o_EnumSettingsW;
static PFN_EnumSettingsExW o_EnumSettingsExW;
static PFN_EnumDevicesW    o_EnumDevicesW;

static void ClearAll(const char* why)
{
    AcquireSRWLockExclusive(&s_lock);
    size_t n = s_modes.size() + s_devs.size();
    s_modes.clear(); s_devs.clear();
    ReleaseSRWLockExclusive(&s_lock);
    InterlockedIncrement(&s_cleared);
    DLOG("DISPLAY: %s - display mode cache cleared (%zu answers forgotten)", why, n);
}

// Answer from the cache; false = ask Windows. Windows rewrites dmSize in its
// answer (220 asked, 188 returned), so the size ASKED for is part of the key
// and the answer is given back byte for byte. A caller that wants driver-
// private bytes (dmDriverExtra) always goes to Windows.
static bool Cacheable(const DEVMODEW* dm)
{
    return dm && dm->dmSize >= offsetof(DEVMODEW, dmFields) && dm->dmSize <= sizeof(DEVMODEW) && dm->dmDriverExtra == 0;
}

static bool ModeFromCache(const Key& k, DWORD num, DEVMODEW* dm, BOOL* ok)
{
    bool hit = false;
    AcquireSRWLockShared(&s_lock);
    auto it = s_modes.find(k);
    if (it != s_modes.end() && ((LONG)num >= 0 || GetTickCount64() - it->second.at < CURRENT_TTL_MS))
    {
        memcpy(dm, &it->second.dm, (std::get<2>(k) >> 16) & 0xFFFF);
        *ok = it->second.ok;
        hit = true;
    }
    ReleaseSRWLockShared(&s_lock);
    return hit;
}

static void ModeToCache(const Key& k, const DEVMODEW* dm, BOOL ok)
{
    ModeEntry e; memset(&e, 0, sizeof(e));
    memcpy(&e.dm, dm, (std::get<2>(k) >> 16) & 0xFFFF);
    e.ok = ok; e.at = GetTickCount64();
    AcquireSRWLockExclusive(&s_lock);
    s_modes[k] = e;
    ReleaseSRWLockExclusive(&s_lock);
}

static BOOL WINAPI h_EnumSettingsExW(LPCWSTR dev, DWORD num, DEVMODEW* dm, DWORD flags)
{
    InterlockedIncrement(&s_calls);
    if (!Cacheable(dm) || (flags >> 16)) return o_EnumSettingsExW(dev, num, dm, flags);
    Key k(dev ? dev : L"", num, flags | ((DWORD)dm->dmSize << 16));
    BOOL ok;
    if (ModeFromCache(k, num, dm, &ok)) { InterlockedIncrement(&s_hits); return ok; }
    ok = o_EnumSettingsExW(dev, num, dm, flags);
    ModeToCache(k, dm, ok);
    return ok;
}

static BOOL WINAPI h_EnumSettingsW(LPCWSTR dev, DWORD num, DEVMODEW* dm)
{
    InterlockedIncrement(&s_calls);
    if (!Cacheable(dm)) return o_EnumSettingsW(dev, num, dm);
    // own key space (bit 15): W and ExW(flags 0) may answer slightly differently
    Key k(dev ? dev : L"", num, 0x8000u | ((DWORD)dm->dmSize << 16));
    BOOL ok;
    if (ModeFromCache(k, num, dm, &ok)) { InterlockedIncrement(&s_hits); return ok; }
    ok = o_EnumSettingsW(dev, num, dm);
    ModeToCache(k, dm, ok);
    return ok;
}
static BOOL WINAPI h_EnumDevicesW(LPCWSTR dev, DWORD num, DISPLAY_DEVICEW* dd, DWORD flags)
{
    InterlockedIncrement(&s_calls);
    if (!dd || dd->cb < offsetof(DISPLAY_DEVICEW, StateFlags) || dd->cb > sizeof(DISPLAY_DEVICEW))
        return o_EnumDevicesW(dev, num, dd, flags);
    Key k(dev ? dev : L"", num, flags | (dd->cb << 16));
    AcquireSRWLockShared(&s_lock);
    auto it = s_devs.find(k);
    bool hit = it != s_devs.end();
    BOOL ok = FALSE;
    if (hit) { DWORD cb = dd->cb; memcpy(dd, &it->second.dd, cb); dd->cb = cb; ok = it->second.ok; }
    ReleaseSRWLockShared(&s_lock);
    if (hit) { InterlockedIncrement(&s_hits); return ok; }
    ok = o_EnumDevicesW(dev, num, dd, flags);
    DevEntry e; memset(&e, 0, sizeof(e));
    memcpy(&e.dd, dd, dd->cb); e.ok = ok;
    AcquireSRWLockExclusive(&s_lock);
    s_devs[k] = e;
    ReleaseSRWLockExclusive(&s_lock);
    return ok;
}

static LRESULT CALLBACK WatchProc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_DISPLAYCHANGE) ClearAll("display mode changed");
    else if (m == WM_DEVICECHANGE && wp == DBT_DEVNODES_CHANGED) ClearAll("devices changed");
    else if (m == WM_SETTINGCHANGE && wp == SPI_SETWORKAREA) ClearAll("work area changed");
    else if (m == WM_TIMER)
    {
        static LONG lastCalls;
        LONG c = s_calls;
        if (c != lastCalls)
            DLOG("DISPLAY: %ld display mode questions so far, %ld answered from the cache (%ld clears)",
                 c, (LONG)s_hits, (LONG)s_cleared);
        lastCalls = c;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static DWORD WINAPI WatchThread(LPVOID)
{
    WNDCLASSW wc = {}; wc.lpfnWndProc = WatchProc; wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"GlidepathDisplayWatch";
    RegisterClassW(&wc);
    // a hidden top-level window: broadcasts (WM_DISPLAYCHANGE) reach it, it is never shown
    HWND w = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    if (!w) { DLOG("DISPLAY: watch window FAILED (%lu) - cache off", GetLastError()); return 0; }
    SetTimer(w, 1, 60000, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) DispatchMessageW(&msg);
    return 0;
}

void DisplaySetLog(PFN_Log fn) { s_log = fn; }

void DisplayInit(const char* ini)
{
    if (!GetPrivateProfileIntA("Fix", "CacheDisplayModes", 0, ini)) return;
    HMODULE u = LoadLibraryA("user32.dll");
    if (!u) return;
    // the watch window first, so no change is missed once answers are kept
    HANDLE t = CreateThread(NULL, 0, WatchThread, NULL, 0, NULL);
    if (!t) { DLOG("DISPLAY: watch thread FAILED - cache off"); return; }
    CloseHandle(t);
    char got[160] = "";
    struct { const char* name; void* det; void** orig; } h[] = {
        { "EnumDisplaySettingsExW", (void*)h_EnumSettingsExW, (void**)&o_EnumSettingsExW },
        { "EnumDisplaySettingsW",   (void*)h_EnumSettingsW,   (void**)&o_EnumSettingsW },
        { "EnumDisplayDevicesW",    (void*)h_EnumDevicesW,    (void**)&o_EnumDevicesW },
    };
    for (auto& x : h)
    {
        void* p = (void*)GetProcAddress(u, x.name);
        if (p && GpHookCode(p, x.det, x.orig))
        { strcat_s(got, sizeof(got), got[0] ? ", " : ""); strcat_s(got, sizeof(got), x.name); }
    }
    DLOG("DISPLAY: display mode cache ON (CacheDisplayModes = 1) - hooked %s", got[0] ? got : "NOTHING");
}
