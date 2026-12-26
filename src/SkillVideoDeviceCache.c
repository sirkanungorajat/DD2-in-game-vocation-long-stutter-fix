// SkillVideoDeviceCache 0.3.1 - made by Claude Opus 5.5, tested by Rajat - MIT license
// REFramework plugin for Dragon's Dogma 2. Fixes the freezes when browsing vocation skills.
//
// Cause: for every skill preview clip the game makes a D3D11 device, decodes the clip on the GPU and copies each frame
// back to the CPU. On AMD drivers that copy (and closing the decoder) can wait 1-4 s, and the game waits with it.
//
// Two things are changed, both only through import tables in memory (no files, no game code, no driver code):
//   cpu_decode : the game's small clips (up to cpu_max_height) are decoded on the CPU, so there is nothing to wait for.
//                Bigger movies (the 1080p/4K story movies) are left exactly as the game wants them.
//   mode=cache : D3D11CreateDevice calls made by the game exe and by Windows Media Foundation reuse one long-lived device.
//                The game renders with D3D12, so its D3D11 devices are only for video.
// Calls from any other module (OptiScaler, SCSKiller, overlays...) are never redirected. Nothing here depends on the GPU
// vendor or driver version. Whenever something is unexpected, the original function is called with the original arguments.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

typedef HRESULT(WINAPI *PFN_CreateDev)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT,
                                      ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef FARPROC(WINAPI *PFN_GetProc)(HMODULE, LPCSTR);
typedef HRESULT(WINAPI *PFN_CreateFactory1)(REFIID, void **);

static HMODULE g_self;
static wchar_t g_dir[MAX_PATH], g_logPath[MAX_PATH], g_iniPath[MAX_PATH];
static int g_enabled = 1, g_mode = 0 /*0 cache, 1 software*/, g_log = 1, g_prewarmDelayMs = 15000, g_prewarm = 1;
static CRITICAL_SECTION g_logCs, g_cacheCs;
static PFN_CreateDev g_realCreate;
static PFN_CreateDev g_exeCreate;   // what the exe's import pointed to before we patched it (keeps OptiScaler in the chain)
static HMODULE g_exe;
static int g_gameCalls = 1;
static int g_cpuDecode = 1, g_cpuMaxHeight = 720;   // the game's clips up to this height decode on the CPU
typedef HRESULT(WINAPI *PFN_ReaderMS)(IMFMediaSource *, IMFAttributes *, IMFSourceReader **);
static PFN_ReaderMS g_realReaderMS;
static volatile LONG g_readers;
static PFN_GetProc g_realGetProc;
static volatile LONG g_hits, g_misses, g_passthrough, g_refused;

// ---------------------------------------------------------------- log
#define LOG_MAX_BYTES (1024 * 1024)   // the file is started over at every game start and never grows past this
static LONG g_logBytes;
static void Log(const char *fmt, ...)
{
    if (!g_log || g_logBytes > LOG_MAX_BYTES) return;
    char buf[1024]; SYSTEMTIME st; GetLocalTime(&st);
    int n = snprintf(buf, sizeof buf, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt); n += vsnprintf(buf + n, sizeof buf - n - 3, fmt, ap); va_end(ap);
    if (n > (int)sizeof buf - 3) n = sizeof buf - 3;
    buf[n++] = '\r'; buf[n++] = '\n';
    EnterCriticalSection(&g_logCs);
    HANDLE h = CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, buf, n, &w, NULL); CloseHandle(h); }
    g_logBytes += n;
    LeaveCriticalSection(&g_logCs);
}

// ---------------------------------------------------------------- target modules
static const wchar_t *k_targets[] = { L"mfplat.dll", L"msmpeg2vdec.dll", L"mfreadwrite.dll", L"mfcore.dll", L"msvproc.dll",
                                      L"msmpeg2adec.dll", L"mfmp4srcsnk.dll", L"rtworkq.dll", NULL };
#define MAX_TARGET_MODS 16
static HMODULE g_targetMods[MAX_TARGET_MODS];
static volatile LONG g_nTargetMods;

static int IsTargetName(const wchar_t *base, int len)
{
    for (int i = 0; k_targets[i]; i++)
        if ((int)wcslen(k_targets[i]) == len && _wcsnicmp(base, k_targets[i], len) == 0) return 1;
    return 0;
}
static int IsTargetModule(HMODULE m)
{
    for (LONG i = 0; i < g_nTargetMods; i++) if (g_targetMods[i] == m) return 1;
    return 0;
}
static int CallerIsTarget(void *ret)
{
    HMODULE m = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m)) return 0;
    return IsTargetModule(m);
}

static int CallerIsExe(void *ret)
{
    HMODULE m = NULL;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m) && m == g_exe;
}

// ---------------------------------------------------------------- device cache
#define MAX_CACHE 12
typedef struct {
    LUID luid; int driverType; UINT flags; D3D_FEATURE_LEVEL level; D3D_FEATURE_LEVEL levels[8]; UINT nLevels;
    ID3D11Device *dev; ID3D11DeviceContext *ctx;
} CacheEntry;
static CacheEntry g_cache[MAX_CACHE];
static int g_nCache;

static const D3D_FEATURE_LEVEL k_defaultLevels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                                                     D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1 };
static const D3D_FEATURE_LEVEL k_prewarmLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                                     D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1 };

// flags that change what kind of device you get: a cached device must match these exactly
#define FLAGS_MUST_MATCH (D3D11_CREATE_DEVICE_DEBUG | D3D11_CREATE_DEVICE_SWITCH_TO_REF | D3D11_CREATE_DEVICE_DEBUGGABLE | \
                          D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS)
// flags we always add to our own devices so one device serves every MF caller
#define FLAGS_ALWAYS (D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT)

static int LevelIn(D3D_FEATURE_LEVEL l, const D3D_FEATURE_LEVEL *arr, UINT n)
{
    if (!arr || !n) { arr = k_defaultLevels; n = sizeof k_defaultLevels / sizeof k_defaultLevels[0]; }
    for (UINT i = 0; i < n; i++) if (arr[i] == l) return 1;
    return 0;
}

static void ProtectMultithread(ID3D11Device *dev)
{
    // ID3D10Multithread: {9B7E4E00-342C-4106-A19F-4F2704F689F0}; vtable: QI, AddRef, Release, Enter, Leave, SetMultithreadProtected
    static const GUID IID_MT = { 0x9b7e4e00, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
    IUnknown *mt = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_MT, (void **)&mt)) && mt) {
        typedef BOOL(WINAPI * PFN_SetMT)(IUnknown *, BOOL);
        PFN_SetMT set = (PFN_SetMT)((void **)*(void **)mt)[5];
        set(mt, TRUE);
        IUnknown_Release(mt);
    }
}

static int AdapterLuid(IDXGIAdapter *a, LUID *out)
{
    memset(out, 0, sizeof *out);
    if (!a) return 1;
    DXGI_ADAPTER_DESC d;
    if (FAILED(IDXGIAdapter_GetDesc(a, &d))) return 0;
    *out = d.AdapterLuid; return 1;
}

static CacheEntry *Find(LUID luid, int driverType, UINT flags, const D3D_FEATURE_LEVEL *lv, UINT n)
{
    for (int i = 0; i < g_nCache; i++) {
        CacheEntry *e = &g_cache[i];
        if (e->luid.LowPart != luid.LowPart || e->luid.HighPart != luid.HighPart || e->driverType != driverType) continue;
        if ((e->flags & FLAGS_MUST_MATCH) != (flags & FLAGS_MUST_MATCH)) continue;
        if (flags & ~e->flags & ~(UINT)D3D11_CREATE_DEVICE_SINGLETHREADED) continue;  // the cached device must have every flag asked for
        if (!LevelIn(e->level, lv, n)) continue;
        HRESULT why = ID3D11Device_GetDeviceRemovedReason(e->dev);
        if (why != S_OK) {  // GPU reset / driver update: drop the dead device, the caller gets a fresh one
            Log("cached device %p was removed (reason 0x%08lX); dropping it", (void *)e->dev, why);
            ID3D11DeviceContext_Release(e->ctx); ID3D11Device_Release(e->dev);
            g_cache[i] = g_cache[--g_nCache];
            i--; continue;
        }
        return e;
    }
    return NULL;
}

// Creates a cache entry with the real function. Called with g_cacheCs held.
static CacheEntry *CreateEntry(PFN_CreateDev create, IDXGIAdapter *adapter, LUID luid, int driverType, UINT flags, const D3D_FEATURE_LEVEL *lv, UINT n, const char *why)
{
    if (g_nCache >= MAX_CACHE) return NULL;
    UINT f = (flags | FLAGS_ALWAYS) & ~(UINT)D3D11_CREATE_DEVICE_SINGLETHREADED;
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; D3D_FEATURE_LEVEL got = 0;
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    HRESULT hr = create(adapter, (D3D_DRIVER_TYPE)driverType, NULL, f, lv, n, D3D11_SDK_VERSION, &dev, &got, &ctx);
    QueryPerformanceCounter(&t1);
    double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    if (FAILED(hr) || !dev) {
        Log("create (%s) adapter luid=%08lX:%08lX type=%d flags=0x%X FAILED hr=0x%08lX (%.1f ms)", why, luid.HighPart, luid.LowPart, driverType, f, hr, ms);
        if (dev) ID3D11Device_Release(dev);
        if (ctx) ID3D11DeviceContext_Release(ctx);
        return NULL;
    }
    ProtectMultithread(dev);
    CacheEntry *e = &g_cache[g_nCache++];
    memset(e, 0, sizeof *e);
    e->luid = luid; e->driverType = driverType; e->flags = f; e->level = got; e->dev = dev; e->ctx = ctx;
    e->nLevels = 0;
    if (lv) for (UINT i = 0; i < n && i < 8; i++) e->levels[e->nLevels++] = lv[i];
    Log("cached new device (%s): adapter luid=%08lX:%08lX type=%d flags=0x%X level=0x%X dev=%p (%.1f ms)", why, luid.HighPart, luid.LowPart,
        driverType, f, got, (void *)dev, ms);
    return e;
}

static HRESULT ReturnEntry(CacheEntry *e, ID3D11Device **ppDev, D3D_FEATURE_LEVEL *pLevel, ID3D11DeviceContext **ppCtx)
{
    if (pLevel) *pLevel = e->level;
    if (ppDev) { ID3D11Device_AddRef(e->dev); *ppDev = e->dev; }
    if (ppCtx) { ID3D11DeviceContext_AddRef(e->ctx); *ppCtx = e->ctx; }
    return (ppDev || ppCtx) ? S_OK : S_FALSE;
}

static HRESULT WINAPI Hook_D3D11CreateDevice(IDXGIAdapter *adapter, D3D_DRIVER_TYPE type, HMODULE sw, UINT flags,
                                              const D3D_FEATURE_LEVEL *lv, UINT n, UINT sdk,
                                              ID3D11Device **ppDev, D3D_FEATURE_LEVEL *pLevel, ID3D11DeviceContext **ppCtx)
{
    void *ret = __builtin_return_address(0);
    if (!g_realCreate) {
        HMODULE d = LoadLibraryW(L"d3d11.dll");
        g_realCreate = d ? (PFN_CreateDev)g_realGetProc(d, "D3D11CreateDevice") : NULL;
        if (!g_realCreate) return E_FAIL;
    }
    int fromExe = g_exeCreate && CallerIsExe(ret);
    PFN_CreateDev real = fromExe ? g_exeCreate : g_realCreate;
    int hw = (adapter && type == D3D_DRIVER_TYPE_UNKNOWN) || (!adapter && type == D3D_DRIVER_TYPE_HARDWARE);
    if (!g_enabled || (g_mode == 1 && fromExe) || !(fromExe || CallerIsTarget(ret)) || sw || !hw || sdk != D3D11_SDK_VERSION) {
        InterlockedIncrement(&g_passthrough);
        return real(adapter, type, sw, flags, lv, n, sdk, ppDev, pLevel, ppCtx);
    }
    HMODULE caller = NULL; wchar_t cname[64] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &caller)) {
        wchar_t p[MAX_PATH]; GetModuleFileNameW(caller, p, MAX_PATH); const wchar_t *b = wcsrchr(p, L'\\'); wcsncpy(cname, b ? b + 1 : p, 63);
    }
    if (g_mode == 1) {
        LONG c = InterlockedIncrement(&g_refused);
        if (c <= 50) Log("software mode: refused D3D11 device to %ls (flags=0x%X) #%ld", cname, flags, c);
        if (ppDev) *ppDev = NULL;
        if (ppCtx) *ppCtx = NULL;
        return DXGI_ERROR_UNSUPPORTED;
    }
    LUID luid;
    if (!AdapterLuid(adapter, &luid)) return real(adapter, type, sw, flags, lv, n, sdk, ppDev, pLevel, ppCtx);
    EnterCriticalSection(&g_cacheCs);
    CacheEntry *e = Find(luid, (int)type, flags, lv, n);
    int hit = e != NULL;
    if (!e) e = CreateEntry(real, adapter, luid, (int)type, flags, lv, n, "first request");
    HRESULT hr = E_FAIL; void *shown = NULL;
    if (e) { shown = e->dev; hr = ReturnEntry(e, ppDev, pLevel, ppCtx); }
    LeaveCriticalSection(&g_cacheCs);
    if (!e) {
        InterlockedIncrement(&g_passthrough);
        return real(adapter, type, sw, flags, lv, n, sdk, ppDev, pLevel, ppCtx);
    }
    LONG c = hit ? InterlockedIncrement(&g_hits) : InterlockedIncrement(&g_misses);
    if (!hit || c <= 30 || c % 50 == 0)
        Log("%s for %ls: luid=%08lX:%08lX flags=0x%X levels=%u -> dev=%p (hits=%ld misses=%ld)", hit ? "reused cached device" : "served new cached device",
            cname, luid.HighPart, luid.LowPart, flags, n, shown, g_hits, g_misses);
    return hr;
}

static FARPROC WINAPI Hook_GetProcAddress(HMODULE m, LPCSTR name)
{
    FARPROC p = g_realGetProc(m, name);
    if (p && ((ULONG_PTR)name >> 16) && strcmp(name, "D3D11CreateDevice") == 0) {
        if (!g_realCreate) g_realCreate = (PFN_CreateDev)p;
        return (FARPROC)Hook_D3D11CreateDevice;
    }
    return p;
}

// ---------------------------------------------------------------- IAT patching
static int PatchSlot(void **slot, void *val)
{
    DWORD old; MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(slot, &mi, sizeof mi)) return 0;
    DWORD rw = (mi.Protect & 0xF0) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;  // never take execute rights away
    if (!VirtualProtect(slot, sizeof(void *), rw, &old)) return 0;
    *slot = val;
    VirtualProtect(slot, sizeof(void *), old, &old);
    return 1;
}

// Patches D3D11CreateDevice and GetProcAddress in a module's normal and delay-load import tables.
static int PatchModule(HMODULE mod, const wchar_t *name)
{
    BYTE *b = (BYTE *)mod; int patched = 0;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    IMAGE_DATA_DIRECTORY *dd = nt->OptionalHeader.DataDirectory;
    if (dd[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress) {
        for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(b + dd[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress); d->Name; d++) {
            if (!d->OriginalFirstThunk) continue;
            IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(b + d->OriginalFirstThunk), *iat = (IMAGE_THUNK_DATA *)(b + d->FirstThunk);
            for (; names->u1.AddressOfData; names++, iat++) {
                if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
                const char *fn = (const char *)((IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData))->Name;
                if (!strcmp(fn, "D3D11CreateDevice")) {
                    if (!g_realCreate) g_realCreate = (PFN_CreateDev)iat->u1.Function;
                    patched += PatchSlot((void **)&iat->u1.Function, (void *)Hook_D3D11CreateDevice);
                } else if (!strcmp(fn, "GetProcAddress")) patched += PatchSlot((void **)&iat->u1.Function, (void *)Hook_GetProcAddress);
            }
        }
    }
    if (dd[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress) {
        for (IMAGE_DELAYLOAD_DESCRIPTOR *d = (IMAGE_DELAYLOAD_DESCRIPTOR *)(b + dd[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress); d->DllNameRVA; d++) {
            IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(b + d->ImportNameTableRVA), *iat = (IMAGE_THUNK_DATA *)(b + d->ImportAddressTableRVA);
            for (; names->u1.AddressOfData; names++, iat++) {
                if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
                const char *fn = (const char *)((IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData))->Name;
                if (!strcmp(fn, "D3D11CreateDevice")) patched += PatchSlot((void **)&iat->u1.Function, (void *)Hook_D3D11CreateDevice);
                else if (!strcmp(fn, "GetProcAddress")) patched += PatchSlot((void **)&iat->u1.Function, (void *)Hook_GetProcAddress);
            }
        }
    }
    int stored = 0;
    for (LONG i = 0; i < g_nTargetMods && !stored; i++)  // reuse the slot of an unloaded module (or the same base)
        if (g_targetMods[i] == mod || g_targetMods[i] == (HMODULE)1) { g_targetMods[i] = mod; stored = 1; }
    if (!stored) {
        LONG i = InterlockedIncrement(&g_nTargetMods) - 1;
        if (i < MAX_TARGET_MODS) g_targetMods[i] = mod; else InterlockedDecrement(&g_nTargetMods);
    }
    Log("patched %ls @%p: %d import slot(s)", name, (void *)mod, patched);
    return patched;
}

// ---------------------------------------------------------------- CPU decoding of the game's clips
// Copy of the caller's attributes without the D3D manager, so the frames are decoded straight into system memory.
static IMFAttributes *CpuAttributes(IMFAttributes *in, int *hadManager)
{
    IMFAttributes *a = NULL; IUnknown *m = NULL; *hadManager = 0;
    if (FAILED(MFCreateAttributes(&a, 8))) return NULL;
    if (in) {
        if (FAILED(IMFAttributes_CopyAllItems(in, a))) { IMFAttributes_Release(a); return NULL; }
        if (SUCCEEDED(IMFAttributes_GetUnknown(in, &MF_SOURCE_READER_D3D_MANAGER, &IID_IUnknown, (void **)&m)) && m) { *hadManager = 1; IUnknown_Release(m); }
    }
    IMFAttributes_DeleteItem(a, &MF_SOURCE_READER_D3D_MANAGER);
    IMFAttributes_SetUINT32(a, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, FALSE);
    IMFAttributes_SetUINT32(a, &MF_SOURCE_READER_DISABLE_DXVA, TRUE);
    return a;
}
// Size of the first video stream, without starting the source. Returns 0 if it cannot be told.
static int VideoSize(IMFMediaSource *ms, UINT32 *w, UINT32 *h)
{
    IMFPresentationDescriptor *pd = NULL; DWORD n = 0; int ok = 0;
    if (!ms || FAILED(IMFMediaSource_CreatePresentationDescriptor(ms, &pd)) || !pd) return 0;
    if (FAILED(IMFPresentationDescriptor_GetStreamDescriptorCount(pd, &n))) n = 0;
    for (DWORD i = 0; i < n && !ok; i++) {
        BOOL sel; IMFStreamDescriptor *sd = NULL; IMFMediaTypeHandler *th = NULL; IMFMediaType *mt = NULL; GUID major; UINT64 sz = 0;
        if (SUCCEEDED(IMFPresentationDescriptor_GetStreamDescriptorByIndex(pd, i, &sel, &sd)) && sd &&
            SUCCEEDED(IMFStreamDescriptor_GetMediaTypeHandler(sd, &th)) && th &&
            SUCCEEDED(IMFMediaTypeHandler_GetMajorType(th, &major)) && IsEqualGUID(&major, &MFMediaType_Video)) {
            if (FAILED(IMFMediaTypeHandler_GetCurrentMediaType(th, &mt)) || !mt) { mt = NULL; IMFMediaTypeHandler_GetMediaTypeByIndex(th, 0, &mt); }
            if (mt && SUCCEEDED(IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &sz)) && sz) { *w = (UINT32)(sz >> 32); *h = (UINT32)sz; ok = 1; }
        }
        if (mt) IMFMediaType_Release(mt);
        if (th) IMFMediaTypeHandler_Release(th);
        if (sd) IMFStreamDescriptor_Release(sd);
    }
    IMFPresentationDescriptor_Release(pd);
    return ok;
}
static HRESULT WINAPI Hook_ReaderMS(IMFMediaSource *ms, IMFAttributes *at, IMFSourceReader **out)
{
    UINT32 w = 0, h = 0; int had = 0; LONG c = InterlockedIncrement(&g_readers); int show = c <= 40 || c % 50 == 0;
    int known = VideoSize(ms, &w, &h);
    if (known && h <= (UINT32)g_cpuMaxHeight) {
        IMFAttributes *a = CpuAttributes(at, &had);
        if (a) {
            HRESULT hr = g_realReaderMS(ms, a, out); IMFAttributes_Release(a);
            if (show || FAILED(hr)) Log("video #%ld %ux%u: CPU decode hr=0x%08lX (game asked for GPU: %s)", c, w, h, hr, had ? "yes" : "no");
            if (SUCCEEDED(hr)) return hr;
        }
    } else if (show) Log("video #%ld %ux%u: left as the game wants it (%s)", c, w, h, known ? "bigger than cpu_max_height" : "size unknown");
    return g_realReaderMS(ms, at, out);
}
static void PatchExeReaders(void)
{
    BYTE *b = (BYTE *)GetModuleHandleW(NULL); int n = 0;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (rva) for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(b + rva); d->Name; d++) {
        if (!d->OriginalFirstThunk || _stricmp((char *)(b + d->Name), "mfreadwrite.dll")) continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(b + d->OriginalFirstThunk), *iat = (IMAGE_THUNK_DATA *)(b + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) || !iat->u1.Function) continue;
            const char *fn = (const char *)((IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData))->Name;
            if (!strcmp(fn, "MFCreateSourceReaderFromMediaSource")) { g_realReaderMS = (PFN_ReaderMS)iat->u1.Function; n += PatchSlot((void **)&iat->u1.Function, (void *)Hook_ReaderMS); }
        }
    }
    Log("game exe: %d source reader import(s) patched for CPU decoding (videos up to %d lines)", n, g_cpuMaxHeight);
}

// Patches only the D3D11CreateDevice import of the game exe.
static void PatchExe(void)
{
    g_exe = GetModuleHandleW(NULL);
    BYTE *b = (BYTE *)g_exe;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (rva) for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(b + rva); d->Name; d++) {
        if (!d->OriginalFirstThunk || _stricmp((char *)(b + d->Name), "d3d11.dll")) continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(b + d->OriginalFirstThunk), *iat = (IMAGE_THUNK_DATA *)(b + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (strcmp((const char *)((IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData))->Name, "D3D11CreateDevice")) continue;
            g_exeCreate = (PFN_CreateDev)iat->u1.Function;
            int ok = g_exeCreate && PatchSlot((void **)&iat->u1.Function, (void *)Hook_D3D11CreateDevice);
            Log("game exe: D3D11CreateDevice import %s (was %p)", ok ? "patched" : "NOT patched", (void *)g_exeCreate);
            if (!ok) g_exeCreate = NULL;
            return;
        }
    }
    Log("game exe: no D3D11CreateDevice import found");
}

typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } SVDC_USTR;
typedef struct { ULONG Flags; const SVDC_USTR *FullDllName; const SVDC_USTR *BaseDllName; PVOID DllBase; ULONG SizeOfImage; } LDR_NOTIF_DATA;
typedef VOID(CALLBACK *PLDR_NOTIF)(ULONG, const LDR_NOTIF_DATA *, PVOID);
typedef LONG(NTAPI *PFN_LdrRegister)(ULONG, PLDR_NOTIF, PVOID, PVOID *);

static VOID CALLBACK OnDll(ULONG reason, const LDR_NOTIF_DATA *d, PVOID ctx)
{
    (void)ctx;
    if (reason == 1 /*loaded*/ && d && d->BaseDllName && IsTargetName(d->BaseDllName->Buffer, d->BaseDllName->Length / 2)) {
        wchar_t n[64] = {0}; int len = d->BaseDllName->Length / 2; if (len > 63) len = 63;
        memcpy(n, d->BaseDllName->Buffer, len * 2);
        PatchModule((HMODULE)d->DllBase, n);
    } else if (reason == 2 /*unloaded*/ && d) {
        for (LONG i = 0; i < g_nTargetMods; i++) if (g_targetMods[i] == (HMODULE)d->DllBase) g_targetMods[i] = (HMODULE)1;
    }
}

// ---------------------------------------------------------------- pre-warm
static void Prewarm(void)
{
    if (!g_realCreate) return;
    HMODULE dx = LoadLibraryW(L"dxgi.dll");
    PFN_CreateFactory1 cf = dx ? (PFN_CreateFactory1)g_realGetProc(dx, "CreateDXGIFactory1") : NULL;
    IDXGIFactory1 *f = NULL;
    if (!cf || FAILED(cf(&IID_IDXGIFactory1, (void **)&f)) || !f) { Log("pre-warm: no DXGI factory"); return; }
    for (UINT i = 0;; i++) {
        IDXGIAdapter1 *a = NULL;
        if (FAILED(IDXGIFactory1_EnumAdapters1(f, i, &a)) || !a) break;
        DXGI_ADAPTER_DESC1 d;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            EnterCriticalSection(&g_cacheCs);
            if (!Find(d.AdapterLuid, D3D_DRIVER_TYPE_UNKNOWN, 0, k_prewarmLevels, 7))
                CreateEntry(g_realCreate, (IDXGIAdapter *)a, d.AdapterLuid, D3D_DRIVER_TYPE_UNKNOWN, 0, k_prewarmLevels, 7, "pre-warm");
            // callers that pass no feature-level list may only get <= 11_0, so keep one of those too
            if (!Find(d.AdapterLuid, D3D_DRIVER_TYPE_UNKNOWN, 0, NULL, 0))
                CreateEntry(g_realCreate, (IDXGIAdapter *)a, d.AdapterLuid, D3D_DRIVER_TYPE_UNKNOWN, 0, NULL, 0, "pre-warm 11_0");
            LeaveCriticalSection(&g_cacheCs);
        }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
    // the default-adapter form (NULL adapter + HARDWARE) that some MF code paths use
    LUID zero = {0};
    EnterCriticalSection(&g_cacheCs);
    if (!Find(zero, D3D_DRIVER_TYPE_HARDWARE, 0, k_prewarmLevels, 7)) CreateEntry(g_realCreate, NULL, zero, D3D_DRIVER_TYPE_HARDWARE, 0, k_prewarmLevels, 7, "pre-warm default");
    if (!Find(zero, D3D_DRIVER_TYPE_HARDWARE, 0, NULL, 0)) CreateEntry(g_realCreate, NULL, zero, D3D_DRIVER_TYPE_HARDWARE, 0, NULL, 0, "pre-warm default 11_0");
    LeaveCriticalSection(&g_cacheCs);
}

static void LoadConfig(void);
static DWORD WINAPI InitThread(LPVOID p)
{
    (void)p;
    // config + log are done here, not in DllMain, so nothing heavy runs under the loader lock
    LoadConfig();
    DeleteFileW(g_logPath);
    Log("SkillVideoDeviceCache 0.3.1 loaded into pid %lu (enabled=%d mode=%s prewarm=%d)", GetCurrentProcessId(), g_enabled, g_mode ? "software" : "cache", g_prewarm);
    if (!g_enabled) return 0;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    PFN_LdrRegister reg = (PFN_LdrRegister)g_realGetProc(ntdll, "LdrRegisterDllNotification");
    static PVOID cookie;
    if (reg) reg(0, OnDll, NULL, &cookie);  // optional: without it only modules that are already loaded get patched
    for (int i = 0; k_targets[i]; i++) {
        HMODULE m = GetModuleHandleW(k_targets[i]);
        if (m && !IsTargetModule(m)) PatchModule(m, k_targets[i]);
    }
    if (!g_realCreate) {
        HMODULE d = LoadLibraryW(L"d3d11.dll");
        if (d) g_realCreate = (PFN_CreateDev)g_realGetProc(d, "D3D11CreateDevice");
    }
    if (g_cpuDecode) PatchExeReaders();
    if (g_gameCalls && g_mode == 0) PatchExe();
    Log("hooks ready (mode=%s), real D3D11CreateDevice=%p", g_mode ? "software" : "cache", (void *)g_realCreate);
    if (g_mode == 0 && g_prewarm) {
        Sleep(g_prewarmDelayMs);
        Prewarm();
        Log("pre-warm done: %d cached device(s)", g_nCache);
    }
    for (LONG last = 0;;) {  // now and then a summary, only when something happened
        Sleep(60000);
        LONG sum = g_hits + g_misses + g_refused;
        if (sum != last) { last = sum; Log("summary: reused=%ld new=%ld refused=%ld passthrough=%ld videos=%ld", g_hits, g_misses, g_refused, g_passthrough, g_readers); }
    }
    return 0;
}

static void LoadConfig(void)
{
    if (GetFileAttributesW(g_iniPath) == INVALID_FILE_ATTRIBUTES) {
        const char *def =
            "; SkillVideoDeviceCache 0.3.1 - made by Claude Opus 5.5, tested by Rajat\r\n"
            "; Fixes the freezes when browsing vocation skills. Restart the game after changing anything here.\r\n"
            "[SkillVideoDeviceCache]\r\n"
            "; 1 = on, 0 = off (the plugin then does nothing)\r\n"
            "enabled=1\r\n"
            "; 1 = decode the game's small clips on the CPU (this is the main fix), 0 = GPU decoding\r\n"
            "cpu_decode=1\r\n"
            "; only videos up to this many lines are decoded on the CPU. The skill clips are 352 lines high.\r\n"
            "; The story movies are 1080 or 2160 lines, so they are left alone.\r\n"
            "cpu_max_height=720\r\n"
            "; 1 = reuse one D3D11 device for the videos the game opens, 0 = let the game make a new one each time\r\n"
            "game_calls=1\r\n"
            "; cache    = Media Foundation reuses one long-lived D3D11 device\r\n"
            "; software = Media Foundation gets no D3D11 device at all (only for troubleshooting)\r\n"
            "mode=cache\r\n"
            "; create the reusable devices this many ms after the game starts, so even the first clip is fast\r\n"
            "prewarm=1\r\n"
            "prewarm_delay_ms=15000\r\n"
            "; write SkillVideoDeviceCache.log next to this file (started over at every game start, at most 1 MB)\r\n"
            "log=1\r\n";
        HANDLE h = CreateFileW(g_iniPath, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, def, (DWORD)strlen(def), &w, NULL); CloseHandle(h); }
    }
    g_enabled = GetPrivateProfileIntW(L"SkillVideoDeviceCache", L"enabled", 1, g_iniPath);
    g_log = GetPrivateProfileIntW(L"SkillVideoDeviceCache", L"log", 1, g_iniPath);
    g_cpuDecode = GetPrivateProfileIntW(L"SkillVideoDeviceCache", L"cpu_decode", 1, g_iniPath);
    g_cpuMaxHeight = GetPrivateProfileIntW(L"SkillVideoDeviceCache", L"cpu_max_height", 720, g_iniPath);
    if (g_cpuMaxHeight < 0) g_cpuMaxHeight = 0;
    g_gameCalls = GetPrivateProfileIntW(L"SkillVideoDeviceCache", L"game_calls", 1, g_iniPath);
    g_prewarm = GetPrivateProfileIntW(L"SkillVideoDeviceCache", L"prewarm", 1, g_iniPath);
    g_prewarmDelayMs = GetPrivateProfileIntW(L"SkillVideoDeviceCache", L"prewarm_delay_ms", 15000, g_iniPath);
    wchar_t mode[32]; GetPrivateProfileStringW(L"SkillVideoDeviceCache", L"mode", L"cache", mode, 32, g_iniPath);
    g_mode = _wcsicmp(mode, L"software") == 0 ? 1 : 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r)
{
    (void)r;
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    g_self = h; DisableThreadLibraryCalls(h);
    // The hooks and the thread live until the game closes, so make sure nobody can unload this DLL under them.
    HMODULE pin; if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)DllMain, &pin)) return FALSE;
    InitializeCriticalSection(&g_logCs); InitializeCriticalSection(&g_cacheCs);
    GetModuleFileNameW(h, g_dir, MAX_PATH);
    wchar_t *slash = wcsrchr(g_dir, L'\\'); if (!slash || slash - g_dir > MAX_PATH - 32) return FALSE;  // path too long: stay out
    slash[1] = 0;
    swprintf(g_logPath, MAX_PATH, L"%lsSkillVideoDeviceCache.log", g_dir);
    swprintf(g_iniPath, MAX_PATH, L"%lsSkillVideoDeviceCache.ini", g_dir);
    g_realGetProc = (PFN_GetProc)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcAddress");
    HANDLE t = CreateThread(NULL, 0, InitThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    return TRUE;
}

// REFramework looks for these; declaring the required version is optional, so only a no-op initialize is exported.
__declspec(dllexport) int reframework_plugin_initialize(const void *param) { (void)param; return 1; }
