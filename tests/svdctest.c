// Outside-game tests for SkillVideoDeviceCache. Opens clips the way the game does: own D3D11CreateDevice import ->
// DXGI device manager -> media source -> MFCreateSourceReaderFromMediaSource -> Lock2DSize on every frame -> release all.
//   svdctest <plugin.dll|none> clips    <clip>...              every clip once: CPU or GPU decoded, checksum of 10 frames
//   svdctest <plugin.dll|none> adapters <clip>                 the same on every graphics adapter, incl. Microsoft's software one
//   svdctest <plugin.dll|none> stress   <seconds> <clip>...    8 threads open/close clips; reports handle and memory growth
//   svdctest <plugin.dll>      unload   <clip>                 FreeLibrary on the plugin, then play a clip
//   svdctest <plugin.dll>      removed  <clip>                 the cached device gets "removed" (as in a driver update); must recover
#define COBJMACROS
#include <initguid.h>
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <psapi.h>
#include <stdio.h>
DEFINE_GUID(T_IID_MT, 0x9b7e4e00, 0x342c, 0x4106, 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0);

typedef struct { HRESULT hr; int frames, gpu; unsigned sum; double ms; UINT32 w, h; void *dev; } Res;
static double Now(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return c.QuadPart * 1000.0 / f.QuadPart; }

static Res Play(const wchar_t *path, IDXGIAdapter *ad, int want)
{
    Res r = {0}; double t0 = Now();
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; IUnknown *mt = NULL, *obj = NULL; IMFDXGIDeviceManager *mgr = NULL; UINT tok;
    IMFAttributes *at = NULL; IMFSourceResolver *sr = NULL; IMFMediaSource *ms = NULL; IMFSourceReader *rd = NULL; IMFMediaType *ty = NULL; MF_OBJECT_TYPE ot;
    r.hr = D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx);
    if (FAILED(r.hr)) r.hr = D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx);
    if (FAILED(r.hr)) return r;
    r.dev = dev;
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &T_IID_MT, (void **)&mt))) { ((BOOL(WINAPI *)(IUnknown *, BOOL))(*(void ***)mt)[5])(mt, TRUE); IUnknown_Release(mt); }
    MFCreateDXGIDeviceManager(&tok, &mgr); IMFDXGIDeviceManager_ResetDevice(mgr, (IUnknown *)dev, tok);
    MFCreateAttributes(&at, 2); IMFAttributes_SetUINT32(at, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE); IMFAttributes_SetUnknown(at, &MF_SOURCE_READER_D3D_MANAGER, (IUnknown *)mgr);
    r.hr = MFCreateSourceResolver(&sr);
    if (SUCCEEDED(r.hr)) r.hr = IMFSourceResolver_CreateObjectFromURL(sr, path, MF_RESOLUTION_MEDIASOURCE | MF_RESOLUTION_CONTENT_DOES_NOT_HAVE_TO_MATCH_EXTENSION_OR_MIME_TYPE, NULL, &ot, &obj);
    if (SUCCEEDED(r.hr)) r.hr = IUnknown_QueryInterface(obj, &IID_IMFMediaSource, (void **)&ms);
    if (SUCCEEDED(r.hr)) r.hr = MFCreateSourceReaderFromMediaSource(ms, at, &rd);
    if (SUCCEEDED(r.hr)) {
        MFCreateMediaType(&ty); IMFMediaType_SetGUID(ty, &MF_MT_MAJOR_TYPE, &MFMediaType_Video); IMFMediaType_SetGUID(ty, &MF_MT_SUBTYPE, &MFVideoFormat_NV12);
        IMFSourceReader_SetStreamSelection(rd, MF_SOURCE_READER_ALL_STREAMS, FALSE); IMFSourceReader_SetStreamSelection(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        r.hr = IMFSourceReader_SetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, ty); IMFMediaType_Release(ty); ty = NULL;
        if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, &ty))) { UINT64 z = 0; IMFMediaType_GetUINT64(ty, &MF_MT_FRAME_SIZE, &z); r.w = z >> 32; r.h = (UINT32)z; IMFMediaType_Release(ty); }
        while (SUCCEEDED(r.hr) && r.frames < want) {
            DWORD i, fl = 0; LONGLONG ts; IMFSample *s = NULL;
            r.hr = IMFSourceReader_ReadSample(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &i, &fl, &ts, &s);
            if (s) {
                IMFMediaBuffer *b = NULL; IMF2DBuffer2 *b2 = NULL; IUnknown *dx = NULL; BYTE *p, *st; LONG pi; DWORD ln;
                IMFSample_GetBufferByIndex(s, 0, &b);
                if (SUCCEEDED(IMFMediaBuffer_QueryInterface(b, &IID_IMFDXGIBuffer, (void **)&dx))) { r.gpu = 1; IUnknown_Release(dx); }
                r.hr = IMFMediaBuffer_QueryInterface(b, &IID_IMF2DBuffer2, (void **)&b2);
                if (SUCCEEDED(r.hr)) {
                    r.hr = IMF2DBuffer2_Lock2DSize(b2, MF2DBuffer_LockFlags_Read, &p, &pi, &st, &ln);
                    if (SUCCEEDED(r.hr)) { for (UINT y = 0; y < r.h; y += 7) for (UINT x = 0; x < r.w; x += 13) r.sum = r.sum * 31 + p[(LONGLONG)y * pi + x]; IMF2DBuffer2_Unlock2D(b2); }
                    IMF2DBuffer2_Release(b2);
                }
                IMFMediaBuffer_Release(b); IMFSample_Release(s); r.frames++;
            }
            if (fl & MF_SOURCE_READERF_ENDOFSTREAM) break;
        }
        IMFSourceReader_Release(rd);
    }
    if (ms) { IMFMediaSource_Shutdown(ms); IMFMediaSource_Release(ms); }
    if (obj) IUnknown_Release(obj);
    if (sr) IMFSourceResolver_Release(sr);
    IMFAttributes_Release(at); IMFDXGIDeviceManager_Release(mgr); ID3D11DeviceContext_Release(ctx); ID3D11Device_Release(dev);
    r.ms = Now() - t0; return r;
}
static int Good(Res r, int want) { return SUCCEEDED(r.hr) && r.frames == want; }
static const wchar_t *Base(const wchar_t *p) { const wchar_t *b = wcsrchr(p, L'\\'); return b ? b + 1 : p; }
static void Show(const char *what, const wchar_t *f, Res r) { printf("%s %ls %ux%u %s frames=%d sum=%08x hr=0x%08lX %.0f ms dev=%p\n", what, Base(f), r.w, r.h, r.gpu ? "GPU" : "CPU", r.frames, r.sum, r.hr, r.ms, r.dev); fflush(stdout); }

static wchar_t **g_clips; static int g_nClips; static volatile LONG g_ok, g_bad, g_stop;
static DWORD WINAPI Worker(void *p)
{
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    for (int i = (int)(INT_PTR)p; !g_stop; i++) { Res r = Play(g_clips[i % g_nClips], NULL, 3 + i % 5); if (Good(r, 3 + i % 5)) InterlockedIncrement(&g_ok); else { if (InterlockedIncrement(&g_bad) < 5) Show("BAD", g_clips[i % g_nClips], r); } }
    CoUninitialize(); return 0;
}
static void Usage(const char *w, DWORD *hnd, double *mb) { PROCESS_MEMORY_COUNTERS_EX m = { sizeof m }; GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&m, sizeof m); GetProcessHandleCount(GetCurrentProcess(), hnd); *mb = m.PrivateUsage / 1048576.0; printf("%s: %ld clips ok, %ld bad, handles=%lu private=%.0f MB\n", w, g_ok, g_bad, *hnd, *mb); fflush(stdout); }

// A D3D11 device on top of a software (WARP) D3D12 device, which can be "removed" on purpose without touching the real GPU.
typedef HRESULT(WINAPI *PFN_On12)(IUnknown *, UINT, const D3D_FEATURE_LEVEL *, UINT, IUnknown *const *, UINT, UINT, ID3D11Device **, ID3D11DeviceContext **, D3D_FEATURE_LEVEL *);
static ID3D12Device *g_d12; static int g_fakeCalls;
static HRESULT WINAPI FakeCreate(IDXGIAdapter *a, D3D_DRIVER_TYPE t, HMODULE sw, UINT fl, const D3D_FEATURE_LEVEL *lv, UINT n, UINT sdk, ID3D11Device **d, D3D_FEATURE_LEVEL *l, ID3D11DeviceContext **c)
{
    if (g_fakeCalls++) return ((HRESULT(WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **))GetProcAddress(GetModuleHandleW(L"d3d11.dll"), "D3D11CreateDevice"))(a, t, sw, fl, lv, n, sdk, d, l, c);
    IDXGIFactory4 *f; IDXGIAdapter *w; CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&f); IDXGIFactory4_EnumWarpAdapter(f, &IID_IDXGIAdapter, (void **)&w);
    HRESULT hr = D3D12CreateDevice((IUnknown *)w, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&g_d12); if (FAILED(hr)) return hr;
    return ((PFN_On12)GetProcAddress(GetModuleHandleW(L"d3d11.dll"), "D3D11On12CreateDevice"))((IUnknown *)g_d12, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, NULL, 0, 0, d, c, l);
}
static int SetImport(const char *fn, void *val)
{
    BYTE *b = (BYTE *)GetModuleHandleW(NULL); IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(b + nt->OptionalHeader.DataDirectory[1].VirtualAddress); d->Name; d++)
        for (IMAGE_THUNK_DATA *n = (IMAGE_THUNK_DATA *)(b + d->OriginalFirstThunk), *i = (IMAGE_THUNK_DATA *)(b + d->FirstThunk); n->u1.AddressOfData; n++, i++)
            if (!IMAGE_SNAP_BY_ORDINAL(n->u1.Ordinal) && !strcmp((char *)((IMAGE_IMPORT_BY_NAME *)(b + n->u1.AddressOfData))->Name, fn)) { DWORD o; VirtualProtect(i, 8, PAGE_READWRITE, &o); i->u1.Function = (ULONG_PTR)val; VirtualProtect(i, 8, o, &o); return 1; }
    return 0;
}

int wmain(int c, wchar_t **v)
{
    if (c < 4) return 1;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    CoInitializeEx(NULL, COINIT_MULTITHREADED); MFStartup(MF_VERSION, 0);
    int bad = 0, removed = !_wcsicmp(v[2], L"removed"); HMODULE pl = NULL;
    if (removed && !SetImport("D3D11CreateDevice", (void *)FakeCreate)) return 5;
    if (_wcsicmp(v[1], L"none")) { pl = LoadLibraryW(v[1]); if (!pl) { printf("plugin load failed %lu\n", GetLastError()); return 2; } Sleep(2000); }
    if (!_wcsicmp(v[2], L"clips")) for (int i = 3; i < c; i++) { Res r = Play(v[i], NULL, 10); Show("clip", v[i], r); bad += !Good(r, 10); }
    else if (!_wcsicmp(v[2], L"adapters")) {
        IDXGIFactory1 *f; CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f); IDXGIAdapter1 *a;
        for (UINT i = 0; SUCCEEDED(IDXGIFactory1_EnumAdapters1(f, i, &a)); i++) {
            DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(a, &d); printf("adapter %u vendor=%04X %ls\n", i, d.VendorId, d.Description);
            for (int k = 0; k < 2; k++) { Res r = Play(v[3], (IDXGIAdapter *)a, 10); Show("  ", v[3], r); bad += !Good(r, 10); } IDXGIAdapter1_Release(a);
        }
    } else if (!_wcsicmp(v[2], L"stress")) {
        g_clips = v + 4; g_nClips = c - 4; HANDLE t[8]; DWORD h0, h1; double m0, m1; int sec = _wtoi(v[3]);
        for (int i = 0; i < 8; i++) t[i] = CreateThread(NULL, 0, Worker, (void *)(INT_PTR)i, 0, NULL);
        Sleep(sec * 1000 / 3); Usage("after warm-up", &h0, &m0); Sleep(sec * 1000 / 3); Usage("middle", &h1, &m1); Sleep(sec * 1000 / 3); g_stop = 1;
        bad += WaitForMultipleObjects(8, t, TRUE, 30000) != WAIT_OBJECT_0; if (bad) printf("HANG\n"); Usage("end", &h1, &m1);
        bad += g_bad || (int)(h1 - h0) > 100 || m1 - m0 > 60;
    } else if (!_wcsicmp(v[2], L"unload")) {
        for (int i = 0; i < 3; i++) FreeLibrary(pl);
        wchar_t n[MAX_PATH]; printf("plugin still loaded after FreeLibrary: %s\n", GetModuleFileNameW(pl, n, MAX_PATH) ? "yes" : "NO"); fflush(stdout);
        Res r = Play(v[3], NULL, 10); Show("clip", v[3], r); bad += !Good(r, 10);
    } else if (removed) {
        ID3D11Device *d = NULL; ID3D11DeviceContext *x = NULL; void *p[3];
        for (int i = 0; i < 3; i++) {
            HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &d, NULL, &x);
            if (FAILED(hr)) { printf("create %d failed 0x%08lX\n", i, hr); return 6; }
            HRESULT why = ID3D11Device_GetDeviceRemovedReason(d); p[i] = d; printf("create %d: dev=%p state=0x%08lX\n", i, p[i], why); ID3D11Device_Release(d); ID3D11DeviceContext_Release(x);
            if (i == 2) bad += why != S_OK || p[2] == p[1];
            if (i == 1) { bad += p[1] != p[0]; ID3D12Device5 *d5; if (FAILED(ID3D12Device_QueryInterface(g_d12, &IID_ID3D12Device5, (void **)&d5))) return 7; ID3D12Device5_RemoveDevice(d5); ID3D12Device5_Release(d5); printf("device removed on purpose\n"); }
        }
        Res r = Play(v[3], NULL, 10); Show("clip", v[3], r); bad += !Good(r, 10);
    }
    printf("RESULT %s\n", bad ? "FAIL" : "PASS"); fflush(stdout);
    MFShutdown(); return bad ? 4 : 0;
}
