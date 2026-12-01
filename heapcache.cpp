// ============================================================================
//  heapcache.cpp - GLIDEPATH 0.5: spare GPU heaps, made ahead of time
// ----------------------------------------------------------------------------
//  Unreal Engine 5 games place most of their resources in heaps they make
//  themselves (ID3D12Device::CreateHeap), so the suballocation pools never see
//  those requests. Making a heap is a trip to Windows' video memory manager,
//  and the call waits until the heap is resident: in Cronos' worst traversal
//  hitches the game made up to 46 heaps in one frame, 90-100 ms of it spent
//  waiting on residency (2026-12-01).
//
//  This learns the heap descriptions the game asks for (size, type, flags,
//  alignment) and keeps a few spare heaps of each, made on a background
//  thread. When the game asks for a heap described exactly like a spare, it
//  gets the spare at once. A spare is a fresh heap made with the same
//  description, never used before, so it is what the game would have got.
//
//  glidepath.ini [Fix]:
//    HeapCache = 1          (read at launch; 0 = off, the default)
//    HeapCacheSpares = 8    spares kept per heap description (1-32)
//    HeapCacheMB = 1024     the most the spares may total (64-8192); none is
//                           made while the card is over 85% of its budget
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <string.h>
#include <map>
#include <vector>
#include <tuple>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log;
#define HLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)
typedef HRESULT (STDMETHODCALLTYPE* PFN_CH)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
bool GpVramFraction(double* used);   // glidepath.cpp: current use / budget of the card

typedef std::tuple<UINT64, UINT, UINT, UINT, UINT, UINT, UINT64, UINT> Key;
static Key KeyOf(const D3D12_HEAP_DESC& d)
{
    return Key(d.SizeInBytes, (UINT)d.Properties.Type, (UINT)d.Properties.CPUPageProperty,
               (UINT)d.Properties.MemoryPoolPreference, d.Properties.CreationNodeMask,
               d.Properties.VisibleNodeMask, d.Alignment, (UINT)d.Flags);
}
struct Slot
{
    D3D12_HEAP_DESC desc;
    std::vector<ID3D12Heap*> spares;
    LONG asked = 0, hits = 0;
};

static SRWLOCK s_lock = SRWLOCK_INIT;
static std::map<Key, Slot> s_slots;
static ID3D12Device* s_dev;
static PFN_CH s_orig;
static int s_on, s_sparesMax = 8;
static UINT64 s_capBytes = 1024ull << 20;
static volatile LONG64 s_spareBytes;
static volatile LONG s_asked, s_hits, s_made, s_skippedBudget, s_failed;
static HANDLE s_wake;

void HeapCacheSetLog(PFN_Log fn) { s_log = fn; }

void HeapCacheInit(const char* ini)
{
    s_on = GetPrivateProfileIntA("Fix", "HeapCache", 0, ini) ? 1 : 0;
    s_sparesMax = GetPrivateProfileIntA("Fix", "HeapCacheSpares", 8, ini);
    if (s_sparesMax < 1) s_sparesMax = 1;
    if (s_sparesMax > 32) s_sparesMax = 32;
    int mb = GetPrivateProfileIntA("Fix", "HeapCacheMB", 1024, ini);
    if (mb < 64) mb = 64;
    if (mb > 8192) mb = 8192;
    s_capBytes = (UINT64)mb << 20;
}

// Heaps worth keeping: GPU memory (default type, or a custom heap in the card's
// memory), not shared or protected, and not tiny or huge.
static bool Cacheable(const D3D12_HEAP_DESC& d)
{
    if (d.Flags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_HARDWARE_PROTECTED)) return false;
    bool gpu = d.Properties.Type == D3D12_HEAP_TYPE_DEFAULT ||
               (d.Properties.Type == D3D12_HEAP_TYPE_CUSTOM && d.Properties.MemoryPoolPreference == D3D12_MEMORY_POOL_L1);
    return gpu && d.SizeInBytes >= (1ull << 20) && d.SizeInBytes <= (256ull << 20);
}

static DWORD WINAPI Refill(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath heap cache");
    for (;;)
    {
        WaitForSingleObject(s_wake, 50);
        for (;;)
        {
            // the slot that most needs a spare: asked for most, fewest spares
            D3D12_HEAP_DESC want = {};
            bool found = false;
            AcquireSRWLockShared(&s_lock);
            LONG best = 0;
            for (auto& kv : s_slots)
            {
                Slot& sl = kv.second;
                if (sl.asked < 2 || (int)sl.spares.size() >= s_sparesMax) continue;
                LONG need = sl.asked - (LONG)sl.spares.size() * 4;
                if (!found || need > best) { best = need; want = sl.desc; found = true; }
            }
            ReleaseSRWLockShared(&s_lock);
            if (!found) break;
            if ((UINT64)s_spareBytes + want.SizeInBytes > s_capBytes) break;
            double used = 0;
            if (GpVramFraction(&used) && used > 0.85) { InterlockedIncrement(&s_skippedBudget); break; }
            ID3D12Heap* h = NULL;
            if (FAILED(s_orig(s_dev, &want, IID_PPV_ARGS(&h))) || !h)
            {
                if (InterlockedIncrement(&s_failed) <= 3) HLOG("HEAPS: a spare heap couldn't be made (%llu MB) - the game makes its own", want.SizeInBytes >> 20);
                break;
            }
            InterlockedIncrement(&s_made);
            InterlockedAdd64(&s_spareBytes, (LONG64)want.SizeInBytes);
            AcquireSRWLockExclusive(&s_lock);
            s_slots[KeyOf(want)].spares.push_back(h);
            ReleaseSRWLockExclusive(&s_lock);
        }
    }
    return 0;
}

void HeapCacheDevice(ID3D12Device* dev, PFN_CH orig)
{
    if (!s_on || s_dev || !orig) return;
    dev->AddRef();
    s_dev = dev; s_orig = orig;
    s_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, Refill, NULL, 0, NULL);
    if (t) CloseHandle(t);
    HLOG("HEAPS: heap cache ON (HeapCache = 1) - up to %d spares per heap description, %llu MB in all, none above 85%% of the card's budget",
         s_sparesMax, s_capBytes >> 20);
}

// S_OK and *pp set: a spare was handed out. S_FALSE: make it the normal way.
HRESULT HeapCacheTake(ID3D12Device* d, const D3D12_HEAP_DESC* hd, REFIID riid, void** pp)
{
    if (!s_on || !s_dev || d != s_dev || !hd || !pp || !Cacheable(*hd)) return S_FALSE;
    InterlockedIncrement(&s_asked);
    ID3D12Heap* h = NULL;
    Key k = KeyOf(*hd);
    AcquireSRWLockExclusive(&s_lock);
    Slot& sl = s_slots[k];
    if (sl.asked == 0) sl.desc = *hd;
    ++sl.asked;
    if (!sl.spares.empty()) { h = sl.spares.back(); sl.spares.pop_back(); ++sl.hits; }
    ReleaseSRWLockExclusive(&s_lock);
    if (s_wake) SetEvent(s_wake);
    if (!h) return S_FALSE;
    InterlockedAdd64(&s_spareBytes, -(LONG64)hd->SizeInBytes);
    HRESULT hr = h->QueryInterface(riid, pp);
    h->Release();
    if (FAILED(hr)) return S_FALSE;
    InterlockedIncrement(&s_hits);
    return S_OK;
}

// One line for the 30-second stats.
void HeapCacheStats()
{
    if (!s_on || !s_dev) return;
    AcquireSRWLockShared(&s_lock);
    size_t kinds = s_slots.size();
    char top[256] = ""; size_t n = 0;
    for (auto& kv : s_slots)
        if (kv.second.asked >= 2 && n < sizeof(top) - 40)
            n += _snprintf_s(top + n, sizeof(top) - n, _TRUNCATE, "%s%lluMB x%ld (%zu spare)", n ? ", " : "",
                             kv.second.desc.SizeInBytes >> 20, kv.second.asked, kv.second.spares.size());
    ReleaseSRWLockShared(&s_lock);
    HLOG("HEAPS: game asked %ld | from spares %ld | spares made %ld, %lld MB held | %zu kinds%s%s | held back at the budget %ld",
         (LONG)s_asked, (LONG)s_hits, (LONG)s_made, (long long)(s_spareBytes >> 20), kinds, top[0] ? ": " : "", top, (LONG)s_skippedBudget);
}
