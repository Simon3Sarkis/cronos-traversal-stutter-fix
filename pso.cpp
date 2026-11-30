// ============================================================================
//  pso.cpp - Glidepath's shader pipeline recorder and preloader
// ----------------------------------------------------------------------------
//  Unreal Engine 5 compiles a burst of graphics pipelines (PSOs) whenever new
//  materials load - a race start, a new track section, a cutscene: 400-650 at
//  once in STAR WARS Galactic Racer. Even with the driver's shader cache warm
//  each one costs a few ms, and the burst holds up the frame (logs:
//  2026-11-30, up to 580 ms cold, 388 ms warm).
//
//  RECORD: every pipeline the game creates through CreatePipelineState (the
//  call UE5 uses for nearly all of them) is written to glidepath_pipelines.bin
//  beside the DLL: its settings, its root signature, and each shader once.
//  PRELOAD: at the next launch, as soon as the game's D3D12 device exists,
//  every recorded pipeline is built on background threads at low priority -
//  the ones first seen after startup (scene changes) first.
//  HOLD: every pipeline built (preloaded or the game's own) is kept alive, and
//  when the game asks for one that already exists it gets that one back at
//  once instead of a new compile. SCSKiller does the same ("held") and this
//  game is fine with it.
//
//  The file holds the game's own compiled shaders, so it stays on the
//  player's PC: it is built by playing, never shipped.
//
//  File: "GPPSO001" + u64 size of the game's exe (a different exe starts a
//  new file), then records: u8 kind, u32 length, payload.
//    'S' shader:          16-byte digest, bytecode
//    'R' root signature:  u64 hash, serialized blob
//    'P' pipeline:        u32 seconds after the device appeared, key
//  A key is the pipeline's stream description with every pointer replaced by
//  what it points to: shaders by digest, the root signature by hash, input
//  layouts and view instancing written out. Two requests with the same key
//  are the same pipeline.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <d3d12.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

typedef HRESULT (STDMETHODCALLTYPE* PFN_CPS)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRS)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
typedef void (*PFN_Log)(const char*, ...);

static PFN_Log s_log = NULL;
#define PLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// Private data on each root signature: the hash of the blob it was made from.
static const GUID GUID_GpRootSigHash = { 0x7c1f4e2a, 0x6b1d, 0x4c0e, { 0x9a, 0x51, 0x3f, 0x22, 0x8d, 0x41, 0x0b, 0x77 } };

static const char FILE_MAGIC[8] = { 'G', 'P', 'P', 'S', 'O', '0', '0', '1' };

// ----------------------------------------------------------------------------
// Settings ([Shaders] in glidepath.ini) and state
// ----------------------------------------------------------------------------
struct PsoCfg { int record = 1, preload = 1, hold = 1, threads = 0, maxHeld = 60000, after = 200; };
static PsoCfg s_cfg;

struct Blob { const BYTE* p; UINT32 n; };

static SRWLOCK s_lock = SRWLOCK_INIT;                        // everything below
static std::unordered_map<std::string, ID3D12PipelineState*> s_held;
static std::unordered_set<std::string> s_knownPso;           // keys in the file
static std::unordered_set<std::string> s_knownShader;        // digests in the file
static std::unordered_set<UINT64>      s_knownRs;            // root signature hashes in the file
static std::unordered_map<std::string, Blob> s_shaderBytes;  // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, Blob>      s_rsBytes;      // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, ID3D12RootSignature*> s_rsMade;   // preload's root signatures
static std::vector<std::pair<UINT32, const std::string*>> s_work;   // (seconds, key) to preload
static std::vector<BYTE> s_fileBuf;

static SRWLOCK      s_wlock = SRWLOCK_INIT;                  // the records waiting to be written
static std::string  s_pending;

static char      s_path[MAX_PATH];
static UINT64    s_exeSize;
static int       s_testIgnoreExe;   // [Shaders] TestIgnoreExe: testing only - preload another exe's file
static HANDLE    s_loaded;            // set when the file has been read
static LONGLONG  s_t0;                // when the device appeared (QPC)
static LONGLONG  s_freq;
static ID3D12Device* s_dev;
static PFN_CPS   s_oCPS;
static PFN_CRS   s_oCRS;

static volatile LONG s_asked, s_served, s_compiled, s_recorded, s_notRecordable;
static volatile LONG s_preTotal, s_preDone, s_preMade, s_preHad, s_preFailed;
static volatile LONG s_preRunning, s_preStarted, s_preStop, s_failRun;
static LONGLONG s_t0Pre;   // when the preload started (QPC)

// The preload waits until the game has made this many pipelines itself: by
// then its device is fully set up (command queues, NVIDIA's own settings).
// Starting at device creation froze Galactic Racer at startup (2026-11-30:
// the driver refused pipelines with E_OUTOFMEMORY and the game never got to
// its first one).
static const LONG PRELOAD_AFTER_GAME_PSOS = 200;   // default for [Shaders] PreloadAfter (testing: lower)
static const DWORD PRELOAD_EXTRA_WAIT_MS  = 5000;
static const LONG PRELOAD_MAX_FAILS_IN_A_ROW = 5;

// ----------------------------------------------------------------------------
// Hashing and byte helpers
// ----------------------------------------------------------------------------
static UINT64 Fnv(const void* p, size_t n, UINT64 h = 1469598103934665603ull)
{
    const BYTE* b = (const BYTE*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

static void Digest(const void* code, size_t n, char out[16])
{
    const BYTE* b = (const BYTE*)code;
    static const BYTE zero[16] = {};
    if (n >= 20 && memcmp(b, "DXBC", 4) == 0 && memcmp(b + 4, zero, 16) != 0) { memcpy(out, b + 4, 16); return; }
    UINT64 a = Fnv(b, n), c = Fnv(b, n, 0x84222325cbf29ce4ull ^ n);
    memcpy(out, &a, 8); memcpy(out + 8, &c, 8);
}

static void Put32(std::string& s, UINT32 v) { s.append((const char*)&v, 4); }
static void Put64(std::string& s, UINT64 v) { s.append((const char*)&v, 8); }

static void Record(char kind, const std::string& payload)
{
    std::string r;
    r.push_back(kind);
    Put32(r, (UINT32)payload.size());
    r += payload;
    AcquireSRWLockExclusive(&s_wlock);
    s_pending += r;
    ReleaseSRWLockExclusive(&s_wlock);
}

// ----------------------------------------------------------------------------
// Stream subobjects: each is laid out like d3dx12's
//   struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; Inner inner; }
// ----------------------------------------------------------------------------
template <class T> struct alignas(void*) Sub { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; T inner; };

enum Kind { K_RAW, K_ROOTSIG, K_SHADER, K_INPUT, K_SO, K_CACHED, K_VIEWINST };
struct SubInfo { size_t off, size, innerSize; Kind kind; };
#define SI(T, k) SubInfo{ offsetof(Sub<T>, inner), sizeof(Sub<T>), sizeof(T), k }

static bool Info(UINT type, SubInfo& si)
{
    switch (type)
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:        si = SI(ID3D12RootSignature*, K_ROOTSIG); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:                    si = SI(D3D12_SHADER_BYTECODE, K_SHADER); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:         si = SI(D3D12_STREAM_OUTPUT_DESC, K_SO); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:                 si = SI(D3D12_BLEND_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:           si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:            si = SI(D3D12_RASTERIZER_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:         si = SI(D3D12_DEPTH_STENCIL_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:          si = SI(D3D12_INPUT_LAYOUT_DESC, K_INPUT); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:    si = SI(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:    si = SI(D3D12_PRIMITIVE_TOPOLOGY_TYPE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: si = SI(D3D12_RT_FORMAT_ARRAY, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:  si = SI(DXGI_FORMAT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:           si = SI(DXGI_SAMPLE_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:             si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:            si = SI(D3D12_CACHED_PIPELINE_STATE, K_CACHED); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:                 si = SI(D3D12_PIPELINE_STATE_FLAGS, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:        si = SI(D3D12_DEPTH_STENCIL_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:       si = SI(D3D12_VIEW_INSTANCING_DESC, K_VIEWINST); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:        si = SI(D3D12_DEPTH_STENCIL_DESC2, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:           si = SI(D3D12_RASTERIZER_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:           si = SI(D3D12_RASTERIZER_DESC2, K_RAW); return true;
    }
    return false;
}

struct ShaderRef { std::string digest; const void* p; UINT32 n; };

// The key of a stream description; false if it can't be recorded (it is then
// left entirely to the driver, as without Glidepath).
static bool MakeKey(const D3D12_PIPELINE_STATE_STREAM_DESC* d, std::string& key, std::vector<ShaderRef>* shaders)
{
    if (!d || !d->pPipelineStateSubobjectStream || !d->SizeInBytes) return false;
    const BYTE* p = (const BYTE*)d->pPipelineStateSubobjectStream;
    const BYTE* end = p + d->SizeInBytes;
    key.clear();
    while (p < end)
    {
        if (end - p < (ptrdiff_t)sizeof(UINT)) return false;
        UINT type = *(const UINT*)p;
        SubInfo si;
        if (!Info(type, si) || (size_t)(end - p) < si.off + si.innerSize) return false;
        const BYTE* in = p + si.off;
        p += si.size;
        std::string pay;
        switch (si.kind)
        {
        case K_RAW: pay.assign((const char*)in, si.innerSize); break;
        case K_ROOTSIG:
        {
            ID3D12RootSignature* rs = *(ID3D12RootSignature* const*)in;
            UINT64 h = 0;
            if (rs)
            {
                UINT sz = sizeof(h);
                if (FAILED(rs->GetPrivateData(GUID_GpRootSigHash, &sz, &h)) || sz != sizeof(h)) return false;
            }
            Put64(pay, h);
            break;
        }
        case K_SHADER:
        {
            const D3D12_SHADER_BYTECODE* sb = (const D3D12_SHADER_BYTECODE*)in;
            char dg[16] = {};
            UINT32 n = (sb->pShaderBytecode && sb->BytecodeLength) ? (UINT32)sb->BytecodeLength : 0;
            if (n)
            {
                Digest(sb->pShaderBytecode, n, dg);
                if (shaders) shaders->push_back({ std::string(dg, 16), sb->pShaderBytecode, n });
            }
            pay.append(dg, 16);
            Put32(pay, n);
            break;
        }
        case K_INPUT:
        {
            const D3D12_INPUT_LAYOUT_DESC* il = (const D3D12_INPUT_LAYOUT_DESC*)in;
            UINT n = il->pInputElementDescs ? il->NumElements : 0;
            Put32(pay, n);
            for (UINT i = 0; i < n; ++i)
            {
                const D3D12_INPUT_ELEMENT_DESC& e = il->pInputElementDescs[i];
                size_t ln = e.SemanticName ? strlen(e.SemanticName) : 0;
                Put32(pay, (UINT32)ln);
                pay.append(e.SemanticName ? e.SemanticName : "", ln);
                Put32(pay, e.SemanticIndex); Put32(pay, e.Format); Put32(pay, e.InputSlot);
                Put32(pay, e.AlignedByteOffset); Put32(pay, e.InputSlotClass); Put32(pay, e.InstanceDataStepRate);
            }
            break;
        }
        case K_SO:
        {
            const D3D12_STREAM_OUTPUT_DESC* so = (const D3D12_STREAM_OUTPUT_DESC*)in;
            if (so->NumEntries || so->NumStrides) return false;   // UE doesn't use stream output
            Put32(pay, so->RasterizedStream);
            break;
        }
        case K_CACHED: continue;   // a driver blob from this machine: not part of the pipeline
        case K_VIEWINST:
        {
            const D3D12_VIEW_INSTANCING_DESC* vi = (const D3D12_VIEW_INSTANCING_DESC*)in;
            UINT n = vi->pViewInstanceLocations ? vi->ViewInstanceCount : 0;
            Put32(pay, vi->ViewInstanceCount); Put32(pay, vi->Flags); Put32(pay, n);
            if (n) pay.append((const char*)vi->pViewInstanceLocations, n * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
            break;
        }
        }
        Put32(key, type);
        Put32(key, (UINT32)pay.size());
        key += pay;
    }
    return !key.empty();
}

// ----------------------------------------------------------------------------
// Rebuilding a stream description from a key (the preload)
// ----------------------------------------------------------------------------
static ID3D12RootSignature* RootSigFor(UINT64 h)
{
    AcquireSRWLockShared(&s_lock);
    auto it = s_rsMade.find(h);
    ID3D12RootSignature* rs = it != s_rsMade.end() ? it->second : NULL;
    auto bt = s_rsBytes.find(h);
    Blob b = bt != s_rsBytes.end() ? bt->second : Blob{ NULL, 0 };
    ReleaseSRWLockShared(&s_lock);
    if (rs || !b.p) return rs;
    // our own call goes through the hooked CreateRootSignature too, so the
    // object gets its hash; the runtime returns the game's object for a
    // blob it has already seen
    ID3D12RootSignature* made = NULL;
    if (FAILED(s_dev->CreateRootSignature(0, b.p, b.n, IID_PPV_ARGS(&made))) || !made) return NULL;
    AcquireSRWLockExclusive(&s_lock);
    auto ins = s_rsMade.emplace(h, made);
    ReleaseSRWLockExclusive(&s_lock);
    if (!ins.second) { made->Release(); return ins.first->second; }
    return made;
}

static HRESULT BuildFromKey(const std::string& key, ID3D12PipelineState** out, const char** why)
{
    // pass 1: the stream's size
    size_t total = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        SubInfo si;
        if (!Info(type, si)) { *why = "unknown subobject"; return E_INVALIDARG; }
        total += si.size;
        q += 8 + len;
    }
    std::vector<UINT64> stream((total + 7) / 8 + 1);
    BYTE* w = (BYTE*)stream.data();
    std::vector<std::vector<D3D12_INPUT_ELEMENT_DESC>> layouts;
    std::vector<std::string> names;
    std::vector<std::vector<D3D12_VIEW_INSTANCE_LOCATION>> views;
    names.reserve(64);
    size_t off = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        const char* pay = &key[q + 8];
        q += 8 + len;
        SubInfo si; Info(type, si);
        BYTE* sub = w + off;
        *(UINT*)sub = type;
        BYTE* in = sub + si.off;
        off += si.size;
        switch (si.kind)
        {
        case K_RAW: memcpy(in, pay, std::min<size_t>(len, si.innerSize)); break;
        case K_ROOTSIG:
        {
            UINT64 h = *(const UINT64*)pay;
            ID3D12RootSignature* rs = h ? RootSigFor(h) : NULL;
            if (h && !rs) { *why = "root signature"; return E_FAIL; }
            *(ID3D12RootSignature**)in = rs;
            break;
        }
        case K_SHADER:
        {
            UINT32 n = *(const UINT32*)(pay + 16);
            D3D12_SHADER_BYTECODE sb = {};
            if (n)
            {
                AcquireSRWLockShared(&s_lock);
                auto it = s_shaderBytes.find(std::string(pay, 16));
                Blob b = it != s_shaderBytes.end() ? it->second : Blob{ NULL, 0 };
                ReleaseSRWLockShared(&s_lock);
                if (!b.p || b.n != n) { *why = "shader"; return E_FAIL; }
                sb.pShaderBytecode = b.p; sb.BytecodeLength = b.n;
            }
            memcpy(in, &sb, sizeof(sb));
            break;
        }
        case K_INPUT:
        {
            const char* r = pay;
            UINT32 n = *(const UINT32*)r; r += 4;
            layouts.emplace_back(n);
            auto& els = layouts.back();
            for (UINT32 i = 0; i < n; ++i)
            {
                UINT32 ln = *(const UINT32*)r; r += 4;
                names.emplace_back(r, ln); r += ln;
                const UINT32* f = (const UINT32*)r; r += 24;
                els[i] = { NULL, f[0], (DXGI_FORMAT)f[1], f[2], f[3], (D3D12_INPUT_CLASSIFICATION)f[4], f[5] };
            }
            // names may have moved while growing: point at them once all are in
            size_t first = names.size() - n;
            for (UINT32 i = 0; i < n; ++i) els[i].SemanticName = names[first + i].c_str();
            D3D12_INPUT_LAYOUT_DESC il = { n ? els.data() : NULL, n };
            memcpy(in, &il, sizeof(il));
            break;
        }
        case K_SO:
        {
            D3D12_STREAM_OUTPUT_DESC so = {};
            so.RasterizedStream = *(const UINT32*)pay;
            memcpy(in, &so, sizeof(so));
            break;
        }
        case K_CACHED: break;
        case K_VIEWINST:
        {
            const UINT32* f = (const UINT32*)pay;
            views.emplace_back(f[2]);
            if (f[2]) memcpy(views.back().data(), pay + 12, f[2] * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
            D3D12_VIEW_INSTANCING_DESC vi = { f[0], f[2] ? views.back().data() : NULL, (D3D12_VIEW_INSTANCING_FLAGS)f[1] };
            memcpy(in, &vi, sizeof(vi));
            break;
        }
        }
    }
    D3D12_PIPELINE_STATE_STREAM_DESC sd = { total, w };
    *why = "driver";
    return s_oCPS(s_dev, &sd, IID_PPV_ARGS(out));
}

// ----------------------------------------------------------------------------
// Holding
// ----------------------------------------------------------------------------
// Keeps `pso` (with a reference of our own) under `key`; returns the one kept.
static void Hold(const std::string& key, ID3D12PipelineState* pso, bool addRef)
{
    if (!s_cfg.hold) { if (!addRef) pso->Release(); return; }
    AcquireSRWLockExclusive(&s_lock);
    bool room = (int)s_held.size() < s_cfg.maxHeld;
    bool added = room && s_held.emplace(key, pso).second;
    ReleaseSRWLockExclusive(&s_lock);
    if (added) { if (addRef) pso->AddRef(); }
    else if (!addRef) pso->Release();
}

// ----------------------------------------------------------------------------
// The file
// ----------------------------------------------------------------------------
static void LoadFile()
{
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "rb") || !f) { PLOG("SHADERS: no %s yet - this session records", strrchr(s_path, '\\') + 1); return; }
    _fseeki64(f, 0, SEEK_END);
    long long size = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (size < 16 || size > (4ll << 30)) { fclose(f); PLOG("SHADERS: %s is unreadable (%lld bytes) - starting a new one", s_path, size); DeleteFileA(s_path); return; }
    s_fileBuf.resize((size_t)size);
    size_t got = fread(s_fileBuf.data(), 1, (size_t)size, f);
    fclose(f);
    const BYTE* b = s_fileBuf.data();
    if (got != (size_t)size || memcmp(b, FILE_MAGIC, 8) != 0)
    {
        PLOG("SHADERS: %s isn't a Glidepath pipeline file - starting a new one", s_path);
        s_fileBuf.clear(); DeleteFileA(s_path); return;
    }
    UINT64 exe = *(const UINT64*)(b + 8);
    if (exe != s_exeSize && !s_testIgnoreExe)
    {
        char old[MAX_PATH];
        _snprintf_s(old, sizeof(old), _TRUNCATE, "%s.old", s_path);
        MoveFileExA(s_path, old, MOVEFILE_REPLACE_EXISTING);
        PLOG("SHADERS: the game's exe changed since the pipelines were recorded (%llu -> %llu bytes) - old file kept as .old, recording anew",
             (unsigned long long)exe, (unsigned long long)s_exeSize);
        s_fileBuf.clear(); return;
    }
    size_t q = 16, good = 16;
    int nS = 0, nR = 0, nP = 0;
    static std::vector<std::string> keys;   // owned here; s_work points into it
    keys.reserve(65536);
    std::vector<std::pair<UINT32, size_t>> work;
    while (q + 5 <= (size_t)size)
    {
        char kind = (char)b[q];
        UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)size) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'S' && len >= 16)
        {
            std::string dg((const char*)pay, 16);
            if (s_knownShader.insert(dg).second) s_shaderBytes[dg] = { pay + 16, len - 16 };
            ++nS;
        }
        else if (kind == 'R' && len >= 8)
        {
            UINT64 h = *(const UINT64*)pay;
            if (s_knownRs.insert(h).second) s_rsBytes[h] = { pay + 8, len - 8 };
            ++nR;
        }
        else if (kind == 'P' && len >= 4)
        {
            std::string key((const char*)pay + 4, len - 4);
            if (s_knownPso.insert(key).second) { keys.push_back(std::move(key)); work.push_back({ *(const UINT32*)pay, keys.size() - 1 }); }
            ++nP;
        }
        else break;
        q += 5 + len;
        good = q;
    }
    if (good < (size_t)size)
    {
        // the end of a record cut off (the game closed mid-write): drop it
        HANDLE h = CreateFileA(s_path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE)
        {
            LARGE_INTEGER li; li.QuadPart = (LONGLONG)good;
            SetFilePointerEx(h, li, NULL, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
        }
        PLOG("SHADERS: %llu bytes at the end of the file were cut off and dropped", (unsigned long long)(size - good));
    }
    // scene changes first (seen after the first minute), then the rest; within each, in the order seen
    std::stable_sort(work.begin(), work.end(), [](const std::pair<UINT32, size_t>& a, const std::pair<UINT32, size_t>& c) {
        return (a.first >= 60) > (c.first >= 60);
    });
    for (auto& wk : work) s_work.push_back({ wk.first, &keys[wk.second] });
    PLOG("SHADERS: %s - %d pipelines, %zu shaders (%.0f MB), %zu root signatures",
         strrchr(s_path, '\\') + 1, (int)s_work.size(), s_shaderBytes.size(), size / 1048576.0, s_rsBytes.size());
}

static void Flush()
{
    std::string out;
    AcquireSRWLockExclusive(&s_wlock);
    out.swap(s_pending);
    ReleaseSRWLockExclusive(&s_wlock);
    if (out.empty()) return;
    bool fresh = GetFileAttributesA(s_path) == INVALID_FILE_ATTRIBUTES;
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "ab") || !f) { PLOG("SHADERS: can't write %s", s_path); return; }
    if (fresh) { fwrite(FILE_MAGIC, 1, 8, f); fwrite(&s_exeSize, 8, 1, f); }
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
}

static double Secs(LONGLONG t) { return t / (double)s_freq; }

static DWORD WINAPI WriterThread(LPVOID)
{
    LONGLONG lastStat = 0;
    for (;;)
    {
        Sleep(2000);
        Flush();
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (s_t0 && Secs(now.QuadPart - lastStat) >= 30)
        {
            lastStat = now.QuadPart;
            AcquireSRWLockShared(&s_lock);
            size_t held = s_held.size();
            ReleaseSRWLockShared(&s_lock);
            char pre[128] = "";
            if (s_preStarted)
                _snprintf_s(pre, sizeof(pre), _TRUNCATE, " | preload %ld of %ld (%ld built, %ld failed)%s",
                            s_preDone, s_preTotal, s_preMade, s_preFailed, s_preStop ? " STOPPED" : s_preRunning ? "" : " done");
            PLOG("SHADERS: game asked %ld | served at once %ld | compiled by the driver %ld (new to the file %ld, not recordable %ld) | held %zu%s",
                 s_asked, s_served, s_compiled, s_recorded, s_notRecordable, held, pre);
        }
    }
}

// ----------------------------------------------------------------------------
// The preload
// ----------------------------------------------------------------------------
static volatile LONG s_next;

static DWORD WINAPI PreloadWorker(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath pipeline preload");
    for (;;)
    {
        if (s_preStop) break;
        LONG i = InterlockedIncrement(&s_next) - 1;
        if (i >= (LONG)s_work.size()) break;
        const std::string& key = *s_work[i].second;
        AcquireSRWLockShared(&s_lock);
        bool have = s_held.count(key) != 0;
        ReleaseSRWLockShared(&s_lock);
        if (have) { InterlockedIncrement(&s_preHad); InterlockedIncrement(&s_preDone); continue; }
        ID3D12PipelineState* pso = NULL;
        const char* why = "";
        HRESULT hr = BuildFromKey(key, &pso, &why);
        if (SUCCEEDED(hr) && pso) { Hold(key, pso, false); InterlockedIncrement(&s_preMade); InterlockedExchange(&s_failRun, 0); }
        else
        {
            if (InterlockedIncrement(&s_preFailed) <= 3)
                PLOG("SHADERS: a recorded pipeline couldn't be built (%s, 0x%08lX)", why, (unsigned long)hr);
            // the driver saying no to several in a row, or running out of memory or losing the
            // device: stop and leave the driver to the game
            LONG run = InterlockedIncrement(&s_failRun);
            if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                run >= PRELOAD_MAX_FAILS_IN_A_ROW)
            {
                if (InterlockedExchange(&s_preStop, 1) == 0)
                    PLOG("SHADERS: preload STOPPED after %ld built (driver: 0x%08lX, %ld failures in a row) - the game carries on as without it",
                         s_preMade, (unsigned long)hr, run);
            }
        }
        InterlockedIncrement(&s_preDone);
    }
    if (InterlockedDecrement(&s_preRunning) == 0)
    {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        PROCESS_MEMORY_COUNTERS_EX pm = { sizeof(pm) };
        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm));
        PLOG("SHADERS: preload %s %.1f s after it started - %ld built, %ld the game had already made, %ld failed | game memory %.0f MB",
             s_preStop ? "STOPPED" : "done", Secs(now.QuadPart - s_t0Pre), s_preMade, s_preHad, s_preFailed, pm.PrivateUsage / 1048576.0);
        // the recorded shader bytes aren't needed any more
        AcquireSRWLockExclusive(&s_lock);
        s_shaderBytes.clear(); s_rsBytes.clear();
        std::vector<BYTE>().swap(s_fileBuf);
        ReleaseSRWLockExclusive(&s_lock);
    }
    return 0;
}

static DWORD WINAPI PreloadStart(LPVOID)
{
    WaitForSingleObject(s_loaded, INFINITE);
    if (!s_cfg.preload || s_work.empty()) return 0;
    // not before the game has set its device up and started on its own pipelines
    while (s_asked < s_cfg.after) Sleep(250);
    Sleep(PRELOAD_EXTRA_WAIT_MS);
    int n = s_cfg.threads > 0 ? s_cfg.threads : 4;
    s_preTotal = (LONG)s_work.size();
    s_preRunning = n;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    s_preStarted = 1;
    s_t0Pre = now.QuadPart;
    PLOG("SHADERS: the game has made %ld pipelines itself - preloading %ld recorded ones on %d threads (scene-change ones first)",
         s_asked, s_preTotal, n);
    for (int i = 0; i < n; ++i)
    {
        HANDLE t = CreateThread(NULL, 0, PreloadWorker, NULL, 0, NULL);
        if (t) CloseHandle(t); else InterlockedDecrement(&s_preRunning);
    }
    return 0;
}

// ----------------------------------------------------------------------------
// Interface (glidepath.cpp)
// ----------------------------------------------------------------------------
void PsoSetLog(PFN_Log fn) { s_log = fn; }

static DWORD WINAPI LoadThread(LPVOID) { LoadFile(); SetEvent(s_loaded); return 0; }

void PsoInit(const char* ini, const char* dir)
{
    s_cfg.record  = GetPrivateProfileIntA("Shaders", "Record", 1, ini) ? 1 : 0;
    s_cfg.preload = GetPrivateProfileIntA("Shaders", "Preload", 1, ini) ? 1 : 0;
    s_cfg.hold    = GetPrivateProfileIntA("Shaders", "Hold", 1, ini) ? 1 : 0;
    s_cfg.threads = GetPrivateProfileIntA("Shaders", "PreloadThreads", 0, ini);
    s_cfg.maxHeld = GetPrivateProfileIntA("Shaders", "MaxHeld", 60000, ini);
    if (s_cfg.threads < 0 || s_cfg.threads > 64) s_cfg.threads = 0;
    if (s_cfg.maxHeld < 0) s_cfg.maxHeld = 60000;
    s_cfg.after   = GetPrivateProfileIntA("Shaders", "PreloadAfter", PRELOAD_AFTER_GAME_PSOS, ini);
    if (s_cfg.after < 0) s_cfg.after = PRELOAD_AFTER_GAME_PSOS;
    s_testIgnoreExe = GetPrivateProfileIntA("Shaders", "TestIgnoreExe", 0, ini);
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    _snprintf_s(s_path, sizeof(s_path), _TRUNCATE, "%sglidepath_pipelines.bin", dir);
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
    s_exeSize = ((UINT64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    PLOG("config: [Shaders] Record = %d | Preload = %d | Hold = %d | PreloadThreads = %d (0 = 4) | MaxHeld = %d",
         s_cfg.record, s_cfg.preload, s_cfg.hold, s_cfg.threads, s_cfg.maxHeld);
    s_loaded = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, LoadThread, NULL, 0, NULL);
    if (t) CloseHandle(t); else SetEvent(s_loaded);
    if (s_cfg.record && (t = CreateThread(NULL, 0, WriterThread, NULL, 0, NULL))) CloseHandle(t);
}

void PsoDeviceReady(ID3D12Device* dev, PFN_CPS oCPS, PFN_CRS oCRS)
{
    if (s_dev || !oCPS) return;
    dev->AddRef();
    s_dev = dev; s_oCPS = oCPS; s_oCRS = oCRS;
    LARGE_INTEGER now; QueryPerformanceCounter(&now); s_t0 = now.QuadPart;
    HANDLE t = CreateThread(NULL, 0, PreloadStart, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

// The file is read once at startup, before the game's device exists; anything
// that touches what it filled in waits for it (it takes well under a second).
static void WaitLoaded() { if (s_loaded) WaitForSingleObject(s_loaded, INFINITE); }

HRESULT PsoCreateRootSignature(ID3D12Device* d, UINT node, const void* blob, SIZE_T len, REFIID riid, void** pp, PFN_CRS orig)
{
    WaitLoaded();
    HRESULT hr = orig(d, node, blob, len, riid, pp);
    if (FAILED(hr) || !pp || !*pp || !blob || !len) return hr;
    UINT64 h = Fnv(blob, len) ^ (UINT64)len;
    ID3D12Object* o = NULL;
    if (SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&o))) && o)
    {
        o->SetPrivateData(GUID_GpRootSigHash, sizeof(h), &h);
        o->Release();
    }
    if (s_cfg.record)
    {
        AcquireSRWLockExclusive(&s_lock);
        bool fresh = s_knownRs.insert(h).second;
        ReleaseSRWLockExclusive(&s_lock);
        if (fresh)
        {
            std::string pay;
            Put64(pay, h);
            pay.append((const char*)blob, len);
            Record('R', pay);
        }
    }
    return hr;
}

HRESULT PsoCreateStream(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp, PFN_CPS orig)
{
    WaitLoaded();
    InterlockedIncrement(&s_asked);
    std::string key;
    std::vector<ShaderRef> shaders;
    if (!pp || !MakeKey(desc, key, &shaders))
    {
        InterlockedIncrement(&s_notRecordable);
        return orig(d, desc, riid, pp);
    }
    if (s_cfg.hold)
    {
        AcquireSRWLockShared(&s_lock);
        auto it = s_held.find(key);
        ID3D12PipelineState* held = it != s_held.end() ? it->second : NULL;
        if (held) held->AddRef();
        ReleaseSRWLockShared(&s_lock);
        if (held)
        {
            HRESULT hr = held->QueryInterface(riid, pp);
            held->Release();
            if (SUCCEEDED(hr)) { InterlockedIncrement(&s_served); return hr; }
        }
    }
    HRESULT hr = orig(d, desc, riid, pp);
    InterlockedIncrement(&s_compiled);
    if (FAILED(hr) || !*pp) return hr;
    ID3D12PipelineState* pso = NULL;
    if (s_cfg.hold && SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&pso))) && pso)
    {
        Hold(key, pso, true);
        pso->Release();
    }
    if (s_cfg.record)
    {
        std::vector<const ShaderRef*> newShaders;
        AcquireSRWLockExclusive(&s_lock);
        bool fresh = s_knownPso.insert(key).second;
        if (fresh)
            for (auto& s : shaders)
                if (s_knownShader.insert(s.digest).second) newShaders.push_back(&s);
        ReleaseSRWLockExclusive(&s_lock);
        if (fresh)
        {
            for (auto* s : newShaders)
            {
                std::string pay = s->digest;
                pay.append((const char*)s->p, s->n);
                Record('S', pay);
            }
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            std::string pay;
            Put32(pay, s_t0 ? (UINT32)Secs(now.QuadPart - s_t0) : 0);
            pay += key;
            Record('P', pay);
            InterlockedIncrement(&s_recorded);
        }
    }
    return hr;
}
