// nvngx_dlssnr.dll proxy for Assetto Corsa + CSP:
// evaluate DLSS 5 Neural Rendering (DLSSNR) on the centre screen only and
// pass the side screens through untouched, to cut NR's GPU cost.
//
// CSP loads this file instead of NVIDIA's nvngx_dlssnr.dll (DLSS_NR_DLL in
// graphics_adjustments.ini). We load the real DLL by full path, forward every
// export to it (stubs.asm), and intercept the D3D12 entry points. In
// EvaluateFeature we decide per call:
//   * centre screen  -> forward to the real DLL (NR runs)
//   * side screen    -> copy Color into Output on CSP's command list, skip NR
//   * one wide image -> copy the side thirds Color->Output, then run NR only on
//                       the centre third through DLSSNR's subrect parameters
//
// Config, log and hotkey: see dlssnr_centre.ini / README.md.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <math.h>
#include "hotkey_text.h"
#define OSD_CLASS_NAME L"dlssnr_centre_osd"
#include "osd.h"

// ---------------------------------------------------------------------------
// Minimal NGX declarations. NVSDK_NGX_Parameter must keep the exact
// declaration order of nvsdk_ngx_defs.h so MSVC builds the same vtable.
// ---------------------------------------------------------------------------
typedef int NVSDK_NGX_Result;
static const unsigned NGX_SUCCESS = 0x1u;
static const unsigned NGX_FAIL = 0xBAD00000u;
static inline bool NgxOk(NVSDK_NGX_Result r) { return (((unsigned)r) & 0xFFF00000u) != NGX_FAIL; }

struct NVSDK_NGX_Handle { unsigned int Id; };
struct ID3D11Resource;

struct NVSDK_NGX_Parameter
{
    virtual void Set(const char *InName, unsigned long long InValue) = 0;
    virtual void Set(const char *InName, float InValue) = 0;
    virtual void Set(const char *InName, double InValue) = 0;
    virtual void Set(const char *InName, unsigned int InValue) = 0;
    virtual void Set(const char *InName, int InValue) = 0;
    virtual void Set(const char *InName, ID3D11Resource *InValue) = 0;
    virtual void Set(const char *InName, ID3D12Resource *InValue) = 0;
    virtual void Set(const char *InName, void *InValue) = 0;

    virtual NVSDK_NGX_Result Get(const char *InName, unsigned long long *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, float *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, double *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, unsigned int *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, int *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, ID3D11Resource **OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, ID3D12Resource **OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, void **OutValue) const = 0;

    virtual void Reset() = 0;
};

// ---------------------------------------------------------------------------
// Export table (shared with stubs.asm)
// ---------------------------------------------------------------------------
extern "C" void *g_realFns[64];
static const char *const kExportNames[] = {
#include "export_names.inc"
};
static const int kExportCount = (int)(sizeof(kExportNames) / sizeof(kExportNames[0]));
enum
{
    IDX_D3D12_CreateFeature = 23,
    IDX_D3D12_EvaluateFeature = 24,
    IDX_D3D12_Init_Ext = 28,
    IDX_D3D12_ReleaseFeature = 30,
};

// Generic signatures: declared arguments beyond the real ones are harmless
// (x64: they are read from the caller's frame and ignored by the callee).
typedef NVSDK_NGX_Result (*PFN_Init_Ext)(unsigned long long, const wchar_t *, void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef NVSDK_NGX_Result (*PFN_CreateFeature)(ID3D12GraphicsCommandList *, int, NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **, uintptr_t, uintptr_t);
typedef NVSDK_NGX_Result (*PFN_EvaluateFeature)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *, void *, uintptr_t, uintptr_t);
typedef NVSDK_NGX_Result (*PFN_ReleaseFeature)(NVSDK_NGX_Handle *, uintptr_t, uintptr_t, uintptr_t);

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
static HMODULE g_self = nullptr;
static HMODULE g_real = nullptr;
static wchar_t g_selfPath[MAX_PATH];
static wchar_t g_acRoot[MAX_PATH];
static wchar_t g_cfgDir[MAX_PATH];
static wchar_t g_iniPath[MAX_PATH];
static wchar_t g_logPath[MAX_PATH];
static wchar_t g_realPath[MAX_PATH];

static HANDLE g_log = INVALID_HANDLE_VALUE;
static SRWLOCK g_logLock = SRWLOCK_INIT;
static SRWLOCK g_initLock = SRWLOCK_INIT;
static volatile LONG g_initState = 0; // 0 = not tried, 1 = ok, -1 = failed
static LARGE_INTEGER g_qpf, g_t0;

struct Config
{
    int mode;               // 0 = proxy off (full NR), 1 = centre-only NR, 2 = NR off (copy only)
    int centreViewIndex;    // per-screen evaluates: index of the centre screen in each frame
    int expectedViews;      // per-screen evaluates per frame (3 for triple)
    double centreTolerance; // CSP-subrect case: |view centre - 0.5| that counts as centre
    double regionStart;     // single wide image: NR region [start, end) as fraction of width
    double regionEnd;
    double wideAspect;      // width/height at or above which an image is a wide triple image
    double frameGapMs;      // gap between evaluate calls that starts a new frame
    unsigned colorState;    // D3D12 state of Color when CSP calls EvaluateFeature
    unsigned outputState;   // D3D12 state of Output when CSP calls EvaluateFeature
    HotkeyDef hkCycle;      // cycles Mode 1 -> 0 -> 2 -> 1
    HotkeyDef hkMode[3];    // jump straight to Mode 0 / 1 / 2 (vk 0 = none)
    int spoofRealModulePath;
    int logEvaluates;
    double statsSeconds;
    int gpuTiming;
    double osdSeconds;      // on-screen mode text after a shortcut switch; 0 = none
    wchar_t realDll[MAX_PATH];
};
static Config g_cfg;
static volatile LONG g_mode = 1;
static FILETIME g_iniTime;
static LARGE_INTEGER g_lastIniCheck;
static bool g_hotWasDown = false;
static bool g_modeKeyWasDown[3] = {false, false, false};
static char g_hotkeyProblems[256] = "";

static const char *ModeName(int m)
{
    switch (m)
    {
    case 0: return "full NR (proxy pass-through)";
    case 1: return "centre-only NR";
    case 2: return "NR off (copy only)";
    default: return "?";
    }
}

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static double NowMs()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - g_t0.QuadPart) * 1000.0 / (double)g_qpf.QuadPart;
}

static void Log(const char *fmt, ...)
{
    if (g_log == INVALID_HANDLE_VALUE)
        return;
    char buf[2048];
    int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%10.1f  ", NowMs());
    if (n < 0)
        n = 0;
    va_list ap;
    va_start(ap, fmt);
    int m = _vsnprintf_s(buf + n, sizeof(buf) - (size_t)n - 2, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (m < 0)
        m = (int)strlen(buf + n);
    n += m;
    buf[n++] = '\r';
    buf[n++] = '\n';
    AcquireSRWLockExclusive(&g_logLock);
    DWORD written = 0;
    WriteFile(g_log, buf, (DWORD)n, &written, nullptr);
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---------------------------------------------------------------------------
// Paths / config
// ---------------------------------------------------------------------------
static void DirOf(const wchar_t *path, wchar_t *out, size_t cap)
{
    wcsncpy_s(out, cap, path, _TRUNCATE);
    wchar_t *s = wcsrchr(out, L'\\');
    if (!s)
        s = wcsrchr(out, L'/');
    if (s)
        *s = 0;
}

static bool FileExists(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool DirExists(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static void IniStr(const wchar_t *key, const wchar_t *def, wchar_t *out, DWORD cap)
{
    GetPrivateProfileStringW(L"centre", key, def, out, cap, g_iniPath);
    // strip trailing spaces / inline ';' comments
    wchar_t *c = wcschr(out, L';');
    if (c)
        *c = 0;
    size_t len = wcslen(out);
    while (len && (out[len - 1] == L' ' || out[len - 1] == L'\t'))
        out[--len] = 0;
}

static long IniLong(const wchar_t *key, long def)
{
    wchar_t buf[64];
    IniStr(key, L"", buf, 64);
    if (!buf[0])
        return def;
    return (long)wcstol(buf, nullptr, 0);
}

static unsigned IniUInt(const wchar_t *key, unsigned def)
{
    wchar_t buf[64];
    IniStr(key, L"", buf, 64);
    if (!buf[0])
        return def;
    return (unsigned)wcstoul(buf, nullptr, 0);
}

static double IniDouble(const wchar_t *key, double def)
{
    wchar_t buf[64];
    IniStr(key, L"", buf, 64);
    if (!buf[0])
        return def;
    return _wtof(buf);
}

// Reads a "Ctrl+Shift+N" style shortcut. A key that isn't in the ini gets def; one that can't be read
// is noted in g_hotkeyProblems (logged) and gets def too.
static HotkeyDef IniHotkey(const wchar_t *key, const wchar_t *def)
{
    wchar_t buf[128];
    IniStr(key, L"\x01", buf, 128);
    HotkeyDef h = {0, false, false, false};
    if (wcscmp(buf, L"\x01") == 0)
    {
        ParseHotkey(def, &h);
        return h;
    }
    if (!ParseHotkey(buf, &h))
    {
        char note[128];
        _snprintf_s(note, sizeof(note), _TRUNCATE, " %ls=\"%ls\"", key, buf);
        strncat_s(g_hotkeyProblems, sizeof(g_hotkeyProblems), note, _TRUNCATE);
        ParseHotkey(def, &h);
    }
    return h;
}

static void LoadConfig()
{
    Config c;
    g_hotkeyProblems[0] = 0;
    c.mode = (int)IniLong(L"Mode", 1);
    c.centreViewIndex = (int)IniLong(L"CentreViewIndex", 1);
    c.expectedViews = (int)IniLong(L"ExpectedViews", 3);
    c.centreTolerance = IniDouble(L"CentreTolerance", 0.17);
    c.regionStart = IniDouble(L"RegionStart", 1.0 / 3.0);
    c.regionEnd = IniDouble(L"RegionEnd", 2.0 / 3.0);
    c.wideAspect = IniDouble(L"WideAspect", 2.5);
    c.frameGapMs = IniDouble(L"FrameGapMs", 4.0);
    c.colorState = IniUInt(L"ColorState", (unsigned)(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    c.outputState = IniUInt(L"OutputState", (unsigned)D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {
        // Old ini files have HotkeyVK / HotkeyCtrl / HotkeyShift / HotkeyAlt instead of Hotkey=Ctrl+Shift+N.
        HotkeyDef old = {(int)IniLong(L"HotkeyVK", 0x4E), IniLong(L"HotkeyCtrl", 1) != 0, IniLong(L"HotkeyShift", 1) != 0, IniLong(L"HotkeyAlt", 0) != 0};
        if (old.vk < 0 || old.vk > 255)
            old.vk = 0;
        char oldName[64];
        HotkeyName(old, oldName, sizeof(oldName));
        wchar_t oldW[64];
        _snwprintf_s(oldW, 64, _TRUNCATE, L"%hs", oldName);
        c.hkCycle = IniHotkey(L"Hotkey", old.vk ? oldW : L"none");
        c.hkMode[0] = IniHotkey(L"HotkeyFull", L"");
        c.hkMode[1] = IniHotkey(L"HotkeyCentre", L"");
        c.hkMode[2] = IniHotkey(L"HotkeyOff", L"");
    }
    c.spoofRealModulePath = (int)IniLong(L"SpoofRealModulePath", 0);
    c.logEvaluates = (int)IniLong(L"LogEvaluates", 60);
    c.statsSeconds = IniDouble(L"StatsSeconds", 5.0);
    c.gpuTiming = (int)IniLong(L"GpuTiming", 1);
    c.osdSeconds = IniDouble(L"OsdSeconds", 2.0);
    if (c.osdSeconds < 0.0)
        c.osdSeconds = 0.0;
    if (c.osdSeconds > 30.0)
        c.osdSeconds = 30.0;
    IniStr(L"RealDll", L"", c.realDll, MAX_PATH);

    if (c.mode < 0 || c.mode > 2)
        c.mode = 1;
    if (c.expectedViews < 1 || c.expectedViews > 8)
        c.expectedViews = 3;
    if (c.centreViewIndex < 0 || c.centreViewIndex >= c.expectedViews)
        c.centreViewIndex = c.expectedViews / 2;
    if (c.regionStart < 0.0)
        c.regionStart = 0.0;
    if (c.regionEnd > 1.0)
        c.regionEnd = 1.0;
    if (c.regionEnd <= c.regionStart + 0.01)
    {
        c.regionStart = 1.0 / 3.0;
        c.regionEnd = 2.0 / 3.0;
    }
    if (c.statsSeconds < 0.5)
        c.statsSeconds = 0.5;
    g_cfg = c;
}

static void LogConfig(const char *why)
{
    Log("[config] %s: Mode=%d (%s) CentreViewIndex=%d ExpectedViews=%d CentreTolerance=%.3f Region=[%.4f, %.4f) WideAspect=%.2f "
        "FrameGapMs=%.2f ColorState=0x%X OutputState=0x%X SpoofRealModulePath=%d",
        why, g_cfg.mode, ModeName(g_cfg.mode), g_cfg.centreViewIndex, g_cfg.expectedViews, g_cfg.centreTolerance,
        g_cfg.regionStart, g_cfg.regionEnd, g_cfg.wideAspect, g_cfg.frameGapMs, g_cfg.colorState, g_cfg.outputState,
        g_cfg.spoofRealModulePath);
    char cyc[64], full[64], centre[64], off[64];
    HotkeyName(g_cfg.hkCycle, cyc, sizeof(cyc));
    HotkeyName(g_cfg.hkMode[0], full, sizeof(full));
    HotkeyName(g_cfg.hkMode[1], centre, sizeof(centre));
    HotkeyName(g_cfg.hkMode[2], off, sizeof(off));
    Log("[config] %s: shortcuts: cycle %s, centre-only %s, full NR %s, NR off %s; on-screen text %.1f s", why, cyc, centre, full, off, g_cfg.osdSeconds);
    if (g_hotkeyProblems[0])
        Log("WARNING: couldn't read these shortcuts, kept the defaults:%s (write them like Ctrl+Shift+N, Alt+F9, F10, Num1)", g_hotkeyProblems);
}

// ---------------------------------------------------------------------------
// GetModuleFileNameW for the real DLL.
//
// nvngx_dlssnr.dll only accepts calls from a module whose file name contains
// "nvngx.dll" (GetModuleHandleExA on its return address + GetModuleFileNameW +
// wcsstr). CSP passes that check by patching the GetModuleFileNameW import of
// the NR DLL it loads: its replacement answers "nvngx.dll" for CSP's own module.
// With this proxy in place CSP patches *our* import table, not the real DLL's.
// So we route the real DLL's GetModuleFileNameW import through our own import
// slot (i.e. through CSP's replacement, whenever CSP has installed it), and the
// real DLL sees exactly what it sees without the proxy.
// ---------------------------------------------------------------------------
static DWORD WINAPI RealModule_GetModuleFileNameW(HMODULE h, LPWSTR buf, DWORD n)
{
    if (g_cfg.spoofRealModulePath && h == g_real && buf && n)
    {
        DWORD len = (DWORD)wcslen(g_selfPath);
        wcsncpy_s(buf, n, g_selfPath, _TRUNCATE);
        if (len >= n)
        {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return n;
        }
        return len;
    }
    return GetModuleFileNameW(h, buf, n); // through the proxy's own (CSP-patched) import
}

// value currently in a module's import slot for `func` (nullptr if not imported)
static void *ReadIatSlot(HMODULE mod, const char *func)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return nullptr;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; ++d)
    {
        if (!d->OriginalFirstThunk)
            continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA *iat = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat)
        {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (strcmp((const char *)ibn->Name, func) == 0)
                return (void *)iat->u1.Function;
        }
    }
    return nullptr;
}

static int PatchIat(HMODULE mod, const char *func, void *hook, void **orig)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return 0;
    int patched = 0;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; ++d)
    {
        if (!d->OriginalFirstThunk)
            continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA *iat = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat)
        {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (strcmp((const char *)ibn->Name, func) != 0)
                continue;
            DWORD old;
            if (VirtualProtect(&iat->u1.Function, sizeof(void *), PAGE_READWRITE, &old))
            {
                if (orig && !*orig)
                    *orig = (void *)iat->u1.Function;
                iat->u1.Function = (ULONG_PTR)hook;
                VirtualProtect(&iat->u1.Function, sizeof(void *), old, &old);
                ++patched;
            }
        }
    }
    return patched;
}

// ---------------------------------------------------------------------------
// Initialisation (lazy: first export call, never inside DllMain)
// ---------------------------------------------------------------------------
static bool InitAll()
{
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_t0);

    GetModuleFileNameW(g_self, g_selfPath, MAX_PATH);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    DirOf(exe, g_acRoot, MAX_PATH);
    wchar_t selfDir[MAX_PATH];
    DirOf(g_selfPath, selfDir, MAX_PATH);

    _snwprintf_s(g_cfgDir, MAX_PATH, _TRUNCATE, L"%s\\dlssnr-centre", g_acRoot);
    if (!DirExists(g_cfgDir))
        wcsncpy_s(g_cfgDir, MAX_PATH, selfDir, _TRUNCATE);

    // ini: next to the DLL first (if CSP loads it in place), else <AC>\dlssnr-centre
    _snwprintf_s(g_iniPath, MAX_PATH, _TRUNCATE, L"%s\\dlssnr_centre.ini", selfDir);
    if (!FileExists(g_iniPath))
        _snwprintf_s(g_iniPath, MAX_PATH, _TRUNCATE, L"%s\\dlssnr_centre.ini", g_cfgDir);

    _snwprintf_s(g_logPath, MAX_PATH, _TRUNCATE, L"%s\\dlssnr_centre.log", g_cfgDir);
    wchar_t prev[MAX_PATH];
    _snwprintf_s(prev, MAX_PATH, _TRUNCATE, L"%s\\dlssnr_centre.prev.log", g_cfgDir);
    MoveFileExW(g_logPath, prev, MOVEFILE_REPLACE_EXISTING);
    g_log = CreateFileW(g_logPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    SYSTEMTIME st;
    GetLocalTime(&st);
    Log("dlssnr-centre proxy (built " __DATE__ " " __TIME__ "), started %04u-%02u-%02u %02u:%02u:%02u, pid %lu",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, GetCurrentProcessId());
    Log("proxy module: %ls", g_selfPath);
    Log("AC root: %ls", g_acRoot);
    Log("ini: %ls (%s)", g_iniPath, FileExists(g_iniPath) ? "found" : "missing, using defaults");

    LoadConfig();
    g_mode = g_cfg.mode;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(g_iniPath, GetFileExInfoStandard, &fa))
        g_iniTime = fa.ftLastWriteTime;
    QueryPerformanceCounter(&g_lastIniCheck);
    LogConfig("loaded");

    if (g_cfg.realDll[0])
    {
        if (g_cfg.realDll[1] == L':' || (g_cfg.realDll[0] == L'\\' && g_cfg.realDll[1] == L'\\'))
            wcsncpy_s(g_realPath, MAX_PATH, g_cfg.realDll, _TRUNCATE);
        else
            _snwprintf_s(g_realPath, MAX_PATH, _TRUNCATE, L"%s\\%s", g_acRoot, g_cfg.realDll);
    }
    else
    {
        _snwprintf_s(g_realPath, MAX_PATH, _TRUNCATE, L"%s\\nvngx_dlssnr.dll", g_acRoot);
    }
    for (wchar_t *c = g_realPath; *c; ++c)
        if (*c == L'/')
            *c = L'\\';

    wchar_t fullReal[MAX_PATH], fullSelf[MAX_PATH];
    GetFullPathNameW(g_realPath, MAX_PATH, fullReal, nullptr);
    GetFullPathNameW(g_selfPath, MAX_PATH, fullSelf, nullptr);
    if (_wcsicmp(fullReal, fullSelf) == 0)
    {
        Log("ERROR: RealDll points at the proxy itself (%ls). Set RealDll in the ini.", fullReal);
        return false;
    }

    double t = NowMs();
    g_real = LoadLibraryExW(fullReal, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_real)
    {
        Log("ERROR: LoadLibrary(%ls) failed, error %lu", fullReal, GetLastError());
        return false;
    }
    Log("real DLL loaded: %ls at %p (%.0f ms)", fullReal, g_real, NowMs() - t);

    {
        void *ours = ReadIatSlot(g_self, "GetModuleFileNameW");
        void *k32 = (void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetModuleFileNameW");
        void *kb = (void *)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "GetModuleFileNameW");
        bool cspHooked = ours && ours != k32 && ours != kb;
        int n = PatchIat(g_real, "GetModuleFileNameW", (void *)RealModule_GetModuleFileNameW, nullptr);
        Log("real DLL's GetModuleFileNameW import routed through the proxy's import: %d slot(s); proxy import %p is %s",
            n, ours, cspHooked ? "CSP's replacement (good: caller check will pass as without the proxy)"
                               : "the plain kernel32 function (CSP has not patched it: NVIDIA's caller check may fail)");
        if (g_cfg.spoofRealModulePath)
            Log("SpoofRealModulePath=1: the real DLL will see the proxy's path as its own");
    }

    int missing = 0;
    for (int i = 0; i < kExportCount; ++i)
    {
        void *p = (void *)GetProcAddress(g_real, kExportNames[i]);
        if (!p)
        {
            ++missing;
            Log("WARNING: real DLL has no export %s", kExportNames[i]);
        }
        g_realFns[i] = p;
    }
    Log("resolved %d/%d exports", kExportCount - missing, kExportCount);
    return g_realFns[IDX_D3D12_EvaluateFeature] != nullptr;
}

extern "C" void ProxyEnsureReal()
{
    if (g_initState != 0)
        return;
    AcquireSRWLockExclusive(&g_initLock);
    if (g_initState == 0)
        g_initState = InitAll() ? 1 : -1;
    ReleaseSRWLockExclusive(&g_initLock);
}

// ---------------------------------------------------------------------------
// Runtime: config hot-reload and hotkey
// ---------------------------------------------------------------------------
static bool ForegroundIsUs()
{
    HWND w = GetForegroundWindow();
    if (!w)
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

// Small text on the centre screen for OsdSeconds after a shortcut switch (osd.h:
// click-through window, created on first use, hidden otherwise).
static void ShowModeOsd(int m)
{
    if (g_cfg.osdSeconds <= 0.0)
        return;
    const wchar_t *t = m == 1 ? L"NR: centre only" : (m == 0 ? L"NR: full (all screens)" : L"NR: off");
    osd::OsdShow(t, GetForegroundWindow(), (UINT)(g_cfg.osdSeconds * 1000.0));
}

static void PollRuntime()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - g_lastIniCheck.QuadPart > g_qpf.QuadPart)
    {
        g_lastIniCheck = now;
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExW(g_iniPath, GetFileExInfoStandard, &fa) && CompareFileTime(&fa.ftLastWriteTime, &g_iniTime) != 0)
        {
            g_iniTime = fa.ftLastWriteTime;
            LoadConfig();
            g_mode = g_cfg.mode;
            LogConfig("reloaded");
        }
    }
    if (HotkeyPressed(g_cfg.hkCycle, g_hotWasDown) && ForegroundIsUs())
    {
        int m = g_mode;
        int next = m == 1 ? 0 : (m == 0 ? 2 : 1);
        g_mode = next;
        Log("[hotkey] mode %d -> %d: %s", m, next, ModeName(next));
        ShowModeOsd(next);
    }
    for (int i = 0; i < 3; ++i)
        if (HotkeyPressed(g_cfg.hkMode[i], g_modeKeyWasDown[i]) && ForegroundIsUs() && g_mode != i)
        {
            Log("[hotkey] mode %d -> %d: %s", (int)g_mode, i, ModeName(i));
            g_mode = i;
            ShowModeOsd(i);
        }
}

// ---------------------------------------------------------------------------
// Stats
// ---------------------------------------------------------------------------
struct Stats
{
    double windowStartMs;
    unsigned calls, forwarded, copied, wide, frames, creates;
};
static Stats g_stats;

// ---------------------------------------------------------------------------
// VRAM readout (diagnostics): this process's video memory use on the GPU that
// NR runs on, against the budget Windows gives it. "sys" is memory that has
// spilled into system RAM; when that grows, the GPU is out of VRAM.
// ---------------------------------------------------------------------------
static IDXGIAdapter3 *g_adapter = nullptr;

static void VramInit(ID3D12Device *dev)
{
    if (g_adapter || !dev)
        return;
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi)
        dxgi = LoadLibraryW(L"dxgi.dll");
    typedef HRESULT(WINAPI * PFN_CF1)(REFIID, void **);
    PFN_CF1 cf = dxgi ? (PFN_CF1)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    IDXGIFactory4 *f = nullptr;
    if (!cf || FAILED(cf(__uuidof(IDXGIFactory4), (void **)&f)) || !f)
    {
        Log("[vram] no DXGI factory: VRAM readout off");
        return;
    }
    LUID luid = dev->GetAdapterLuid();
    if (FAILED(f->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter3), (void **)&g_adapter)))
        g_adapter = nullptr;
    f->Release();
    Log("[vram] readout %s", g_adapter ? "on" : "off (adapter not found)");
}

// fills buf with " | VRAM 12.3/14.9 GB, sys 0.4 GB" (or "" when unavailable)
static void VramText(char *buf, size_t n)
{
    buf[0] = 0;
    if (!g_adapter)
        return;
    DXGI_QUERY_VIDEO_MEMORY_INFO loc = {}, sys = {};
    if (FAILED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &loc)))
        return;
    g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &sys);
    const double GB = 1024.0 * 1024.0 * 1024.0;
    _snprintf_s(buf, n, _TRUNCATE, " | VRAM %.2f/%.2f GB, sys %.2f GB", loc.CurrentUsage / GB, loc.Budget / GB,
                sys.CurrentUsage / GB);
}

// ---------------------------------------------------------------------------
// Per-call classification
// ---------------------------------------------------------------------------
enum Kind
{
    K_PASS = 0,  // forward untouched
    K_CENTRE,    // per-screen centre view: forward
    K_SIDE,      // per-screen side view: copy Color->Output, skip NR
    K_WIDE,      // one wide image: copy sides, NR on centre region via subrects
    K_OFFCOPY,   // mode 2: copy Color->Output, skip NR
};
static const char *KindName(int k)
{
    switch (k)
    {
    case K_PASS: return "pass";
    case K_CENTRE: return "centre:NR";
    case K_SIDE: return "side:copy";
    case K_WIDE: return "wide:split";
    case K_OFFCOPY: return "off:copy";
    default: return "?";
    }
}

struct Res
{
    ID3D12Resource *r;
    D3D12_RESOURCE_DESC d;
    bool ok;
};

struct Call
{
    Res color, output, depth, mvec;
    bool cspSub;
    unsigned csx, csy, csw, csh;
    bool cspOutSub;
    unsigned osx, osy, osw, osh;
    int kind;
    int viewIdx;
    const char *method;
    bool frameStart;
    double dtUs;
};

// pointer-cycle tracker (per-screen views with their own Output textures)
struct PtrTracker
{
    void *cur[8];
    int curN;
    void *last[8];
    int lastN;
    int stable;
};
// frame-gap tracker (calls closer together than FrameGapMs belong to one frame)
struct GapTracker
{
    double lastMs;
    int curLen;
    int lastLen;
    int stable;
};
static PtrTracker g_ptr;
static GapTracker g_gap;
static int g_lock = 0;        // 0 = none, 1 = pointer-cycle, 2 = frame-gap
static void *g_lockKeys[8];   // Output texture of each view, in frame order
static const char *g_lastMethod = "";
static int g_lastKindLogged[8];
static bool g_subTouched = false;
static bool g_wideDisabled = false;
static int g_wideFailures = 0;
static unsigned g_callNo = 0;
static bool g_warnedCopy = false;

static void ResetTrackers()
{
    memset(&g_ptr, 0, sizeof(g_ptr));
    memset(&g_gap, 0, sizeof(g_gap));
    g_lock = 0;
    memset(g_lockKeys, 0, sizeof(g_lockKeys));
}

static int PtrTrack(void *key)
{
    PtrTracker &t = g_ptr;
    if (t.curN > 0 && key == t.cur[0])
    {
        bool same = t.curN == t.lastN;
        for (int i = 0; same && i < t.curN; ++i)
            same = t.cur[i] == t.last[i];
        if (same)
            t.stable++;
        else
        {
            t.stable = 0;
            memcpy(t.last, t.cur, sizeof(t.cur));
            t.lastN = t.curN;
        }
        t.curN = 0;
    }
    else
    {
        for (int i = 1; i < t.curN; ++i)
            if (t.cur[i] == key)
            {
                t.curN = 0;
                t.stable = 0;
                t.lastN = 0;
                break;
            }
    }
    if (t.curN >= 8)
    {
        t.curN = 0;
        t.stable = 0;
        t.lastN = 0;
    }
    int idx = t.curN;
    t.cur[t.curN++] = key;
    return idx;
}

static int GapTrack(double nowMs, double gapMs)
{
    GapTracker &g = g_gap;
    if (g.lastMs == 0.0 || nowMs - g.lastMs > gapMs)
    {
        if (g.curLen > 0)
        {
            if (g.curLen == g.lastLen)
                g.stable++;
            else
            {
                g.stable = 0;
                g.lastLen = g.curLen;
            }
        }
        g.curLen = 0;
    }
    g.lastMs = nowMs;
    return g.curLen++;
}

static bool GetRes(const NVSDK_NGX_Parameter *p, const char *name, Res *out)
{
    out->r = nullptr;
    out->ok = false;
    ID3D12Resource *r = nullptr;
    if (NgxOk(p->Get(name, &r)) && r)
    {
        out->r = r;
        out->d = r->GetDesc();
        out->ok = out->d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    }
    return out->ok;
}

static bool GetUI(const NVSDK_NGX_Parameter *p, const char *name, unsigned *v)
{
    unsigned x = 0;
    if (NgxOk(p->Get(name, &x)))
    {
        *v = x;
        return true;
    }
    return false;
}

static void ClassifyInner(const NVSDK_NGX_Parameter *p, Call *c, double nowMs)
{
    memset(c, 0, sizeof(*c));
    c->kind = K_PASS;
    c->viewIdx = -1;
    c->method = "-";
    c->frameStart = true;

    GetRes(p, "DLSSNR.Color", &c->color);
    GetRes(p, "DLSSNR.Output", &c->output);
    GetRes(p, "DLSSNR.Depth", &c->depth);
    GetRes(p, "DLSSNR.MVec", &c->mvec);

    unsigned w = 0;
    if (GetUI(p, "DLSSNR.ColorSubrectWidth", &w) && w > 0 && c->color.ok && w < (unsigned)c->color.d.Width)
    {
        c->cspSub = true;
        c->csw = w;
        GetUI(p, "DLSSNR.ColorSubrectBaseX", &c->csx);
        GetUI(p, "DLSSNR.ColorSubrectBaseY", &c->csy);
        if (!GetUI(p, "DLSSNR.ColorSubrectHeight", &c->csh) || !c->csh)
            c->csh = c->color.d.Height;
        unsigned ow = 0;
        if (GetUI(p, "DLSSNR.OutputSubrectWidth", &ow) && ow > 0)
        {
            c->cspOutSub = true;
            c->osw = ow;
            GetUI(p, "DLSSNR.OutputSubrectBaseX", &c->osx);
            GetUI(p, "DLSSNR.OutputSubrectBaseY", &c->osy);
            if (!GetUI(p, "DLSSNR.OutputSubrectHeight", &c->osh) || !c->osh)
                c->osh = c->csh;
        }
    }

    // trackers always run so they are warm when the mode changes
    void *key = c->output.r ? (void *)c->output.r : (void *)c->color.r;
    int pIdx = PtrTrack(key);
    int gIdx = GapTrack(nowMs, g_cfg.frameGapMs);

    int mode = g_mode;
    if (mode == 0 || !c->color.ok || !c->output.ok)
    {
        c->frameStart = gIdx == 0;
        return;
    }

    if (mode == 2)
    {
        c->kind = K_OFFCOPY;
        c->method = "mode2";
        c->frameStart = gIdx == 0;
        return;
    }

    if (c->cspSub)
    {
        double cx = ((double)c->csx + 0.5 * (double)c->csw) / (double)c->color.d.Width;
        c->kind = fabs(cx - 0.5) <= g_cfg.centreTolerance ? K_CENTRE : K_SIDE;
        c->method = "csp-subrect";
        c->frameStart = gIdx == 0;
        return;
    }

    if ((double)c->color.d.Width >= g_cfg.wideAspect * (double)c->color.d.Height)
    {
        c->kind = g_wideDisabled ? K_PASS : K_WIDE;
        c->method = g_wideDisabled ? "wide(disabled)" : "wide";
        c->frameStart = true;
        return;
    }

    // Per-screen views. Lock onto a detection method with hysteresis so one
    // irregular frame cannot flip NR onto a side screen.
    const int ev = g_cfg.expectedViews;
    bool ptrGood = g_ptr.stable >= 2 && g_ptr.lastN == ev;
    bool gapGood = g_gap.stable >= 3 && g_gap.lastLen == ev;
    if (g_lock == 1 && !ptrGood && g_ptr.stable >= 2)
        g_lock = 0; // a different stable texture pattern took over
    if (g_lock == 2 && !gapGood && g_gap.stable >= 3)
        g_lock = 0;
    if (g_lock == 0)
    {
        if (ptrGood)
            g_lock = 1;
        else if (gapGood)
            g_lock = 2;
    }
    if (g_lock == 1 && ptrGood)
        memcpy(g_lockKeys, g_ptr.last, sizeof(g_lockKeys));

    int idx = -1;
    (void)pIdx;
    if (g_lock == 1)
    {
        // classify by texture identity: robust to where the cycle "starts"
        for (int i = 0; i < ev; ++i)
            if (g_lockKeys[i] == key)
                idx = i;
        if (idx < 0)
        {
            c->method = "pointer-cycle(new texture)";
            c->frameStart = gIdx == 0;
            return;
        }
        c->method = "pointer-cycle";
        c->frameStart = idx == 0;
    }
    else if (g_lock == 2 && gIdx < ev)
    {
        idx = gIdx;
        c->method = "frame-gap";
        c->frameStart = gIdx == 0;
    }
    else if (g_ptr.stable >= 2 && g_ptr.lastN == 1 && g_gap.lastLen <= 1)
    {
        c->method = "single-view";
        c->frameStart = true;
        return; // one ordinary view per frame: nothing to split
    }
    else
    {
        c->method = "learning";
        c->frameStart = gIdx == 0;
        return;
    }
    c->viewIdx = idx;
    c->kind = idx == g_cfg.centreViewIndex ? K_CENTRE : K_SIDE;
}

static bool Classify(const NVSDK_NGX_Parameter *p, Call *c, double nowMs)
{
    __try
    {
        ClassifyInner(p, c, nowMs);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// --- copies on CSP's command list ---
struct CopyJob
{
    unsigned sx, sy, w, h, dx, dy;
};

static void Barrier(D3D12_RESOURCE_BARRIER *b, ID3D12Resource *r, unsigned before, unsigned after)
{
    memset(b, 0, sizeof(*b));
    b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b->Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b->Transition.pResource = r;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b->Transition.StateBefore = (D3D12_RESOURCE_STATES)before;
    b->Transition.StateAfter = (D3D12_RESOURCE_STATES)after;
}

static bool CopyCompatible(const Call *c)
{
    return c->color.ok && c->output.ok && c->color.d.Format == c->output.d.Format &&
           c->color.d.SampleDesc.Count == 1 && c->output.d.SampleDesc.Count == 1;
}

static void RecordCopies(ID3D12GraphicsCommandList *cmd, const Call *c, const CopyJob *jobs, int n)
{
    if (c->color.r == c->output.r || n <= 0)
        return;
    const unsigned cs = g_cfg.colorState, os = g_cfg.outputState;
    const unsigned src = (unsigned)D3D12_RESOURCE_STATE_COPY_SOURCE, dst = (unsigned)D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_RESOURCE_BARRIER b[2];
    int nb = 0;
    if (cs != src)
        Barrier(&b[nb++], c->color.r, cs, src);
    if (os != dst)
        Barrier(&b[nb++], c->output.r, os, dst);
    if (nb)
        cmd->ResourceBarrier((UINT)nb, b);

    D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
    dl.pResource = c->output.r;
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dl.SubresourceIndex = 0;
    sl.pResource = c->color.r;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.SubresourceIndex = 0;
    for (int i = 0; i < n; ++i)
    {
        const CopyJob &j = jobs[i];
        if (!j.w || !j.h)
            continue;
        D3D12_BOX box = {j.sx, j.sy, 0, j.sx + j.w, j.sy + j.h, 1};
        cmd->CopyTextureRegion(&dl, j.dx, j.dy, 0, &sl, &box);
    }

    nb = 0;
    if (cs != src)
        Barrier(&b[nb++], c->color.r, src, cs);
    if (os != dst)
        Barrier(&b[nb++], c->output.r, dst, os);
    if (nb)
        cmd->ResourceBarrier((UINT)nb, b);
}

static unsigned MinU(unsigned a, unsigned b) { return a < b ? a : b; }

// whole image (or CSP's subrect) Color -> Output
static bool CopyWhole(ID3D12GraphicsCommandList *cmd, const Call *c)
{
    if (!CopyCompatible(c))
        return false;
    CopyJob j = {};
    unsigned cw = (unsigned)c->color.d.Width, ch = c->color.d.Height;
    unsigned ow = (unsigned)c->output.d.Width, oh = c->output.d.Height;
    if (c->cspSub)
    {
        j.sx = c->csx;
        j.sy = c->csy;
        j.dx = c->cspOutSub ? c->osx : c->csx;
        j.dy = c->cspOutSub ? c->osy : c->csy;
        j.w = c->csw;
        j.h = c->csh;
        if (c->cspOutSub && (c->osw != c->csw || c->osh != c->csh))
            return false; // NR would scale: cannot stand in with a copy
    }
    else
    {
        if (cw != ow || ch != oh)
            return false;
        j.w = cw;
        j.h = ch;
    }
    if (j.sx >= cw || j.sy >= ch || j.dx >= ow || j.dy >= oh)
        return false;
    j.w = MinU(j.w, MinU(cw - j.sx, ow - j.dx));
    j.h = MinU(j.h, MinU(ch - j.sy, oh - j.dy));
    RecordCopies(cmd, c, &j, 1);
    return true;
}

static void SetSub(NVSDK_NGX_Parameter *p, const char *prefix, unsigned x, unsigned y, unsigned w, unsigned h)
{
    char name[96];
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectBaseX", prefix);
    p->Set(name, x);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectBaseY", prefix);
    p->Set(name, y);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectWidth", prefix);
    p->Set(name, w);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectHeight", prefix);
    p->Set(name, h);
}

// scale a [x0, x1) range of a width-W image onto a resource of width rw
static void ScaleRange(unsigned x0, unsigned x1, unsigned W, unsigned rw, unsigned *ox, unsigned *ow)
{
    unsigned a = (unsigned)((unsigned long long)x0 * rw / W);
    unsigned b = (unsigned)((unsigned long long)x1 * rw / W);
    if (b > rw)
        b = rw;
    *ox = a;
    *ow = b > a ? b - a : 0;
}

// wide image: copy the sides and point DLSSNR at the centre region
static bool PrepareWide(ID3D12GraphicsCommandList *cmd, NVSDK_NGX_Parameter *p, const Call *c)
{
    if (!CopyCompatible(c))
        return false;
    unsigned W = (unsigned)c->color.d.Width, H = c->color.d.Height;
    if ((unsigned)c->output.d.Width != W || c->output.d.Height != H)
        return false;
    unsigned x0 = (unsigned)floor(g_cfg.regionStart * W + 0.5);
    unsigned x1 = (unsigned)floor(g_cfg.regionEnd * W + 0.5);
    if (x1 > W)
        x1 = W;
    if (x1 < x0 + 64)
        return false;

    CopyJob jobs[2] = {};
    int n = 0;
    if (x0 > 0)
    {
        jobs[n].sx = 0;
        jobs[n].dx = 0;
        jobs[n].w = x0;
        jobs[n].h = H;
        ++n;
    }
    if (x1 < W)
    {
        jobs[n].sx = x1;
        jobs[n].dx = x1;
        jobs[n].w = W - x1;
        jobs[n].h = H;
        ++n;
    }
    RecordCopies(cmd, c, jobs, n);

    SetSub(p, "DLSSNR.Color", x0, 0, x1 - x0, H);
    SetSub(p, "DLSSNR.Output", x0, 0, x1 - x0, H);
    unsigned ox, ow;
    if (c->depth.ok)
    {
        ScaleRange(x0, x1, W, (unsigned)c->depth.d.Width, &ox, &ow);
        SetSub(p, "DLSSNR.Depth", ox, 0, ow, c->depth.d.Height);
    }
    if (c->mvec.ok)
    {
        ScaleRange(x0, x1, W, (unsigned)c->mvec.d.Width, &ox, &ow);
        SetSub(p, "DLSSNR.MVec", ox, 0, ow, c->mvec.d.Height);
    }
    g_subTouched = true;
    return true;
}

// after a wide split, put full-size subrects back before forwarding anything else
static void RestoreFullSubrects(NVSDK_NGX_Parameter *p, const Call *c)
{
    if (c->color.ok)
        SetSub(p, "DLSSNR.Color", 0, 0, (unsigned)c->color.d.Width, c->color.d.Height);
    if (c->output.ok)
        SetSub(p, "DLSSNR.Output", 0, 0, (unsigned)c->output.d.Width, c->output.d.Height);
    if (c->depth.ok)
        SetSub(p, "DLSSNR.Depth", 0, 0, (unsigned)c->depth.d.Width, c->depth.d.Height);
    if (c->mvec.ok)
        SetSub(p, "DLSSNR.MVec", 0, 0, (unsigned)c->mvec.d.Width, c->mvec.d.Height);
}

// 0 = forward, 1 = handled (skip NR), -1 = error -> forward
static int ActInner(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Parameter *pc, Call *c)
{
    NVSDK_NGX_Parameter *p = const_cast<NVSDK_NGX_Parameter *>(pc);
    switch (c->kind)
    {
    case K_SIDE:
    case K_OFFCOPY:
    {
        bool ok = CopyWhole(cmd, c);
        if (!ok)
        {
            if (!g_warnedCopy)
            {
                g_warnedCopy = true;
                Log("WARNING: cannot stand in for NR with a copy (formats/sizes differ: color %llux%u fmt %d, output %llux%u fmt %d); forwarding",
                    c->color.d.Width, c->color.d.Height, (int)c->color.d.Format, c->output.d.Width, c->output.d.Height, (int)c->output.d.Format);
            }
            c->kind = K_PASS;
            return 0;
        }
        return 1;
    }
    case K_WIDE:
        if (!PrepareWide(cmd, p, c))
        {
            c->kind = K_PASS;
            if (g_subTouched)
                RestoreFullSubrects(p, c);
        }
        return 0;
    default:
        if (g_subTouched && !c->cspSub)
            RestoreFullSubrects(p, c);
        return 0;
    }
}

static int Act(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Parameter *p, Call *c)
{
    __try
    {
        return ActInner(cmd, p, c);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
}

// --- diagnostics ---
static void DumpParamsInner(const NVSDK_NGX_Parameter *p)
{
    static const char *const kNames[] = {
        "DLSSNR.Width", "DLSSNR.Height", "DLSSNR.InputWidth", "DLSSNR.InputHeight", "DLSSNR.OutputWidth",
        "DLSSNR.OutputHeight", "DLSSNR.Output.Width", "DLSSNR.Output.Height", "DLSSNR.Upscaling", "DLSSNR.Scale",
        "DLSSNR.ScalingRatio", "DLSSNR.Style", "DLSSNR.Intensity", "DLSSNR.LocalToneStrength",
        "DLSSNR.LocalStructureStrength", "DLSSNR.SkinStructureStrength", "DLSSNR.UseAutoMask", "DLSSNR.MaskBlendMode",
        "DLSSNR.UICorrection", "DLSSNR.Reset", "DLSSNR.Enabled", "DLSSNR.DepthInverted", "DLSSNR.MVecScaleX",
        "DLSSNR.MVecScaleY", "DLSSNR.Hint.Render.Preset", "DLSSNR.ColorSubrectBaseX", "DLSSNR.ColorSubrectBaseY",
        "DLSSNR.ColorSubrectWidth", "DLSSNR.ColorSubrectHeight", "DLSSNR.OutputSubrectBaseX",
        "DLSSNR.OutputSubrectBaseY", "DLSSNR.OutputSubrectWidth", "DLSSNR.OutputSubrectHeight",
        "DLSSNR.DepthSubrectWidth", "DLSSNR.MVecSubrectWidth", "DLSS.Enable.Output.Subrects",
        "DLSS.Render.Subrect.Dimensions.Width", "DLSS.Render.Subrect.Dimensions.Height",
    };
    char line[1536];
    int n = 0;
    line[0] = 0;
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i)
    {
        unsigned u = 0;
        int si = 0;
        float f = 0.f;
        bool hu = NgxOk(p->Get(kNames[i], &u));
        bool hi = NgxOk(p->Get(kNames[i], &si));
        bool hf = NgxOk(p->Get(kNames[i], &f));
        if (!hu && !hi && !hf)
            continue;
        int m = _snprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, " %s=", kNames[i] + (kNames[i][4] == 'N' ? 7 : 0));
        if (m < 0)
            break;
        n += m;
        if (hu)
            m = _snprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, "%u", u);
        else if (hi)
            m = _snprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, "%d", si);
        else
            m = 0;
        if (m < 0)
            break;
        n += m;
        if (hf)
        {
            m = _snprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, "%s%.3ff", (hu || hi) ? "/" : "", f);
            if (m < 0)
                break;
            n += m;
        }
    }
    Log("  params:%s", line[0] ? line : " (none of the known numeric parameters are set)");
}

static void DumpParams(const NVSDK_NGX_Parameter *p)
{
    __try
    {
        DumpParamsInner(p);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        Log("  params: <exception while reading>");
    }
}

static void LogRes(const char *name, const Res &r)
{
    if (!r.r)
        Log("  %-6s -", name);
    else
        Log("  %-6s %p %llux%u fmt=%d flags=0x%X%s", name, r.r, r.d.Width, r.d.Height, (int)r.d.Format, (unsigned)r.d.Flags,
            r.ok ? "" : " (not a 2D texture)");
}

static void MaybeLogStats(double nowMs)
{
    if (g_stats.windowStartMs == 0.0)
    {
        g_stats.windowStartMs = nowMs;
        return;
    }
    double dt = (nowMs - g_stats.windowStartMs) / 1000.0;
    if (dt < g_cfg.statsSeconds)
        return;
    char vram[96];
    VramText(vram, sizeof(vram));
    Log("[stats] mode=%d %s | %.1f fps (frames seen by NR) | per s: %.1f calls, %.1f to NR, %.1f copied, %.1f wide | %u feature creates%s",
        (int)g_mode, ModeName(g_mode), g_stats.frames / dt, g_stats.calls / dt, g_stats.forwarded / dt, g_stats.copied / dt,
        g_stats.wide / dt, g_stats.creates, vram);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.windowStartMs = nowMs;
}

// ---------------------------------------------------------------------------
// Pre-hooks (stubs.asm PRE macro). They get the caller's register arguments and
// return 0 = jump to the real export, 1 = return Success without calling it,
// 2 = return Fail. The real export is only ever entered with a jmp, so it sees
// CSP's own return address: nvngx_dlssnr.dll accepts only calls whose return
// address lies in the NGX core, which CSP arranges. Calling it from here would
// fail with NVSDK_NGX_Result_FAIL_PlatformError.
// ---------------------------------------------------------------------------
enum
{
    PRE_FORWARD = 0,
    PRE_HANDLED = 1,
    PRE_FAIL = 2
};

static bool RealReady(int idx)
{
    ProxyEnsureReal();
    return g_realFns[idx] != nullptr;
}

extern "C" int ProxyInitExtPre(unsigned long long appId, const wchar_t *path, void *dev, uintptr_t ver)
{
    if (!RealReady(IDX_D3D12_Init_Ext))
        return PRE_FAIL;
    wchar_t p[MAX_PATH] = L"";
    __try
    {
        if (path)
            wcsncpy_s(p, MAX_PATH, path, _TRUNCATE);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        wcscpy_s(p, MAX_PATH, L"<unreadable>");
    }
    Log("NVSDK_NGX_D3D12_Init_Ext(appId=0x%llX, path=%ls, device=%p, sdkVersion=0x%llX) -> forwarded (result: see CSP log)", appId, p,
        dev, (unsigned long long)ver);
    VramInit((ID3D12Device *)dev);
    return PRE_FORWARD;
}

extern "C" int ProxyCreateFeaturePre(ID3D12GraphicsCommandList *cmd, int feature, NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **out)
{
    if (!RealReady(IDX_D3D12_CreateFeature))
        return PRE_FAIL;
    char vram[96];
    VramText(vram, sizeof(vram));
    g_stats.creates++;
    Log("NVSDK_NGX_D3D12_CreateFeature(cmd=%p, feature=%d, params=%p) -> forwarded%s", cmd, feature, p, vram);
    if (p)
        DumpParams(p);
    ResetTrackers();
    return PRE_FORWARD;
}

extern "C" int ProxyReleaseFeaturePre(NVSDK_NGX_Handle *h)
{
    if (!RealReady(IDX_D3D12_ReleaseFeature))
        return PRE_FAIL;
    unsigned id = 0;
    __try
    {
        if (h)
            id = h->Id;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    Log("NVSDK_NGX_D3D12_ReleaseFeature(handle id %u) -> forwarded", id);
    ResetTrackers();
    return PRE_FORWARD;
}

extern "C" int ProxyEvaluatePre(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Handle *h, const NVSDK_NGX_Parameter *p, void *cb)
{
    if (!RealReady(IDX_D3D12_EvaluateFeature))
        return PRE_FAIL;
    if (!cmd || !p)
        return PRE_FORWARD;

    PollRuntime();

    double nowMs = NowMs();
    static double s_prevMs = 0.0;
    double dtUs = s_prevMs > 0.0 ? (nowMs - s_prevMs) * 1000.0 : 0.0;
    s_prevMs = nowMs;
    unsigned callNo = ++g_callNo;

    Call c;
    if (!Classify(p, &c, nowMs))
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            Log("WARNING: exception while reading evaluate parameters; forwarding untouched");
        }
        return PRE_FORWARD;
    }
    c.dtUs = dtUs;

    bool detail = (int)callNo <= g_cfg.logEvaluates;
    if (detail)
    {
        unsigned hid = 0;
        __try
        {
            if (h)
                hid = h->Id;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        Log("[eval #%u] dt=%.0f us cmd=%p type=%d handle=%u -> %s (view %d, %s)%s", callNo, dtUs, cmd, (int)cmd->GetType(), hid,
            KindName(c.kind), c.viewIdx, c.method, c.frameStart ? " frame-start" : "");
        LogRes("color", c.color);
        LogRes("output", c.output);
        LogRes("depth", c.depth);
        LogRes("mvec", c.mvec);
        if (c.cspSub)
            Log("  CSP subrect: color (%u,%u %ux%u) output %s(%u,%u %ux%u)", c.csx, c.csy, c.csw, c.csh, c.cspOutSub ? "" : "n/a ",
                c.osx, c.osy, c.osw, c.osh);
        if (callNo <= 3)
            DumpParams(p);
    }
    if (strcmp(c.method, g_lastMethod) != 0)
    {
        Log("[classify] call #%u: method %s -> %s (kind %s, view %d, color %llux%u)", callNo, g_lastMethod, c.method, KindName(c.kind),
            c.viewIdx, c.color.ok ? c.color.d.Width : 0ull, c.color.ok ? c.color.d.Height : 0u);
        g_lastMethod = c.method;
    }

    int acted = Act(cmd, p, &c);
    if (acted < 0)
    {
        static bool warned2 = false;
        if (!warned2)
        {
            warned2 = true;
            Log("WARNING: exception while preparing call #%u; forwarding untouched", callNo);
        }
        c.kind = K_PASS;
        acted = 0;
    }

    g_stats.calls++;
    if (c.frameStart)
        g_stats.frames++;
    if (acted == 1)
        g_stats.copied++;
    else
    {
        g_stats.forwarded++;
        if (c.kind == K_WIDE)
            g_stats.wide++;
    }

    int k = c.kind & 7;
    if (!g_lastKindLogged[k])
    {
        g_lastKindLogged[k] = 1;
        Log("[first] call #%u was the first '%s' call", callNo, KindName(c.kind));
    }
    MaybeLogStats(nowMs);
    return acted == 1 ? PRE_HANDLED : PRE_FORWARD;
}

// ---------------------------------------------------------------------------
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}
