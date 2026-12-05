// Where Winds Meet VR - loader (phase 1: logging only).
// Built as d3d11.dll (PROXY_D3D11) or dxgi.dll (PROXY_DXGI) and placed next to wwm.exe. Every export is forwarded
// to the System32 DLL (generated jmp thunks, gen/<dll>_thunks.cpp); device / factory creation is logged.
// Nothing in the game is patched in this phase. Log: %LOCALAPPDATA%\WWMVR\wwmvr_loader.log
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <intrin.h>
#include <cstdio>
#include <string>
#include <atomic>
#include "../common/log.h"
#include "../common/config.h"

#define LOADER_VERSION "0.1.1"
#ifdef PROXY_D3D11
#define PROXY_NAME L"d3d11.dll"
#else
#define PROXY_NAME L"dxgi.dll"
#endif

extern "C" void* g_fwd[];
extern "C" const char* const g_fwdNames[];
extern "C" const int g_fwdCount;

static HMODULE g_self, g_real;
static std::wstring g_gameDir, g_modDir;
static std::atomic<bool> g_started{false};
static std::atomic<int> g_nCreateDevice{0}, g_nCreateFactory{0};
static DWORD g_startTick;

static HMODULE Real() {
    if (!g_real) {
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        g_real = LoadLibraryW((std::wstring(sys) + L"\\" + PROXY_NAME).c_str());
    }
    return g_real;
}
static FARPROC RealProc(const char* n) { HMODULE m = Real(); return m ? GetProcAddress(m, n) : nullptr; }

static HRESULT WINAPI FailStub() { return E_NOTIMPL; }
extern "C" void* ResolveFwd(int i) {
    void* p = (void*)RealProc(g_fwdNames[i]);
    if (!p) p = (void*)FailStub;
    g_fwd[i] = p;   // pointer-sized store is atomic on x64
    return p;
}

static std::string ModuleOf(void* addr) {
    HMODULE m = nullptr;
    wchar_t n[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &m))
        GetModuleFileNameW(m, n, MAX_PATH);
    const wchar_t* b = wcsrchr(n, L'\\');
    char out[300];
    snprintf(out, sizeof(out), "%ls+0x%llx", b ? b + 1 : n, (unsigned long long)((uintptr_t)addr - (uintptr_t)m));
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
static LONG CALLBACK CrashVeh(EXCEPTION_POINTERS* ep) {
    static std::atomic<int> n{0};
    DWORD c = ep->ExceptionRecord->ExceptionCode;
    if (c != EXCEPTION_ACCESS_VIOLATION && c != EXCEPTION_ILLEGAL_INSTRUCTION && c != EXCEPTION_STACK_OVERFLOW &&
        c != EXCEPTION_PRIV_INSTRUCTION && c != 0xC0000409)
        return EXCEPTION_CONTINUE_SEARCH;
    if (n++ >= 20) return EXCEPTION_CONTINUE_SEARCH;
    LOGE("exception 0x%08lx at %s (thread %lu) info %llx %llx [first-chance]", c, ModuleOf(ep->ExceptionRecord->ExceptionAddress).c_str(),
         GetCurrentThreadId(), (unsigned long long)ep->ExceptionRecord->ExceptionInformation[0],
         (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    xrb::LogFlush();
    return EXCEPTION_CONTINUE_SEARCH;
}

static void LogModules(const char* tag) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (s == INVALID_HANDLE_VALUE) { LOGW("module snapshot failed (%lu)", GetLastError()); return; }
    MODULEENTRY32W me = { sizeof(me) };
    int n = 0;
    std::string line;
    for (BOOL ok = Module32FirstW(s, &me); ok; ok = Module32NextW(s, &me)) {
        char b[400];
        snprintf(b, sizeof(b), "%ls@%p ", me.szModule, me.modBaseAddr);
        line += b;
        if (++n % 6 == 0) { LOGI("  [%s] %s", tag, line.c_str()); line.clear(); }
    }
    if (!line.empty()) LOGI("  [%s] %s", tag, line.c_str());
    LOGI("modules (%s): %d", tag, n);
    CloseHandle(s);
}

static int ThreadCount() {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (s == INVALID_HANDLE_VALUE) return -1;
    THREADENTRY32 te = { sizeof(te) };
    int n = 0;
    DWORD pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(s, &te); ok; ok = Thread32Next(s, &te)) if (te.th32OwnerProcessID == pid) n++;
    CloseHandle(s);
    return n;
}

static const char* kDefaultConfig =
    "# Where Winds Meet VR loader settings. Read once when the game starts.\n"
    "\n"
    "# Log level 0..4 (error, warn, info, debug, trace) for wwmvr\\wwmvr_loader.log\n"
    "LogLevel = 2\n"
    "\n"
    "# Log access violations etc. (first chance, max 20) with module + offset.\n"
    "CrashLog = 1\n"
    "\n"
    "# Seconds between heartbeat lines in the log.\n"
    "HeartbeatSec = 10\n";

static int g_heartbeat = 10;

static DWORD WINAPI MonitorThread(void*) {
    Sleep(2000);
    LogModules("t+2s");
    DWORD next = 30, lastMods = 0;
    for (;;) {
        Sleep(g_heartbeat * 1000);
        DWORD up = (GetTickCount() - g_startTick) / 1000;
        PROCESS_MEMORY_COUNTERS pmc = { sizeof(pmc) };
        GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
        LOGI("alive %lus: threads %d, mem %llu MB, CreateDevice %d, CreateFactory %d", up, ThreadCount(),
             (unsigned long long)(pmc.WorkingSetSize >> 20), g_nCreateDevice.load(), g_nCreateFactory.load());
        if (up >= next && lastMods != next) { lastMods = next; LogModules(next == 30 ? "t+30s" : "t+120s"); next = next == 30 ? 120 : 0xFFFFFFFF; }
    }
}

static void Startup() {
    bool exp = false;
    if (!g_started.compare_exchange_strong(exp, true)) return;
    g_startTick = GetTickCount();
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_gameDir = exe;
    g_gameDir = g_gameDir.substr(0, g_gameDir.find_last_of(L'\\') + 1);
    // Mod files (config, logs, later the core) live OUTSIDE the game folder: the game's resource check reacts to
    // unknown files in its folders. Folder: %LOCALAPPDATA%/WWMVR
    wchar_t la[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH);
    g_modDir = std::wstring(la) + L"\\WWMVR\\";
    CreateDirectoryW(g_modDir.c_str(), nullptr);
    std::wstring cfgPath = g_modDir + L"loader.txt";
    xrb::WriteDefaultConfig(cfgPath.c_str(), kDefaultConfig);
    xrb::Config cfg;
    cfg.Load(cfgPath.c_str());
    xrb::LogInit((g_modDir + L"wwmvr_loader.log").c_str(), cfg.GetInt("LogLevel", 2));
    g_heartbeat = cfg.GetInt("HeartbeatSec", 10);
    if (g_heartbeat < 1) g_heartbeat = 1;
    LOGI("WWM VR loader " LOADER_VERSION " as %ls (built " __DATE__ " " __TIME__ "), pid %lu", PROXY_NAME, GetCurrentProcessId());
    LOGI("exe: %ls", exe);
    LOGI("cmd: %ls", GetCommandLineW());
    LOGI("real %ls at %p, %d forwarded exports", PROXY_NAME, Real(), g_fwdCount);
    if (cfg.GetBool("CrashLog", true)) AddVectoredExceptionHandler(0, CrashVeh);
    CloseHandle(CreateThread(nullptr, 0, MonitorThread, nullptr, 0, nullptr));
}

// ---------------------------------------------------------------------------------------------------------------
// own exports
#ifdef PROXY_D3D11
typedef HRESULT(WINAPI* PFN_CreateDevice)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                          ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
typedef HRESULT(WINAPI* PFN_CreateDeviceAndSwapChain)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT,
                                                      UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**,
                                                      D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
typedef HRESULT(WINAPI* PFN_On12CreateDevice)(IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, IUnknown* const*, UINT, UINT,
                                              ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);

extern "C" HRESULT WINAPI Own_D3D11CreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT fl, const D3D_FEATURE_LEVEL* lv,
                                                UINT nlv, UINT sdk, ID3D11Device** dev, D3D_FEATURE_LEVEL* outLv,
                                                ID3D11DeviceContext** ctx) {
    Startup();
    static auto f = (PFN_CreateDevice)RealProc("D3D11CreateDevice");
    HRESULT hr = f ? f(a, t, sw, fl, lv, nlv, sdk, dev, outLv, ctx) : E_FAIL;
    int n = ++g_nCreateDevice;
    LOGI("D3D11CreateDevice #%d from %s: adapter %p type %d flags 0x%x levels %u -> 0x%08lx dev %p fl 0x%x", n,
         ModuleOf(_ReturnAddress()).c_str(), a, t, fl, nlv, hr, dev ? *dev : nullptr, outLv ? *outLv : 0);
    return hr;
}
extern "C" HRESULT WINAPI Own_D3D11CreateDeviceAndSwapChain(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT fl,
                                                            const D3D_FEATURE_LEVEL* lv, UINT nlv, UINT sdk,
                                                            const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc, ID3D11Device** dev,
                                                            D3D_FEATURE_LEVEL* outLv, ID3D11DeviceContext** ctx) {
    Startup();
    static auto f = (PFN_CreateDeviceAndSwapChain)RealProc("D3D11CreateDeviceAndSwapChain");
    HRESULT hr = f ? f(a, t, sw, fl, lv, nlv, sdk, sd, sc, dev, outLv, ctx) : E_FAIL;
    int n = ++g_nCreateDevice;
    LOGI("D3D11CreateDeviceAndSwapChain #%d from %s: flags 0x%x -> 0x%08lx; sc %ux%u fmt %d count %u windowed %d swap %d", n,
         ModuleOf(_ReturnAddress()).c_str(), fl, hr, sd ? sd->BufferDesc.Width : 0, sd ? sd->BufferDesc.Height : 0,
         sd ? sd->BufferDesc.Format : 0, sd ? sd->BufferCount : 0, sd ? sd->Windowed : 0, sd ? sd->SwapEffect : 0);
    return hr;
}
extern "C" HRESULT WINAPI Own_D3D11On12CreateDevice(IUnknown* d12, UINT fl, const D3D_FEATURE_LEVEL* lv, UINT nlv,
                                                    IUnknown* const* q, UINT nq, UINT mask, ID3D11Device** dev,
                                                    ID3D11DeviceContext** ctx, D3D_FEATURE_LEVEL* outLv) {
    Startup();
    static auto f = (PFN_On12CreateDevice)RealProc("D3D11On12CreateDevice");
    HRESULT hr = f ? f(d12, fl, lv, nlv, q, nq, mask, dev, ctx, outLv) : E_FAIL;
    LOGI("D3D11On12CreateDevice from %s: flags 0x%x queues %u -> 0x%08lx", ModuleOf(_ReturnAddress()).c_str(), fl, nq, hr);
    return hr;
}
#else
typedef HRESULT(WINAPI* PFN_CF)(REFIID, void**);
typedef HRESULT(WINAPI* PFN_CF2)(UINT, REFIID, void**);
static void LogFactory(const char* fn, void* ret, HRESULT hr) {
    LOGI("%s #%d from %s -> 0x%08lx", fn, ++g_nCreateFactory, ModuleOf(ret).c_str(), hr);
}
extern "C" HRESULT WINAPI Own_CreateDXGIFactory(REFIID r, void** o) {
    Startup(); static auto f = (PFN_CF)RealProc("CreateDXGIFactory");
    HRESULT hr = f ? f(r, o) : E_FAIL; LogFactory("CreateDXGIFactory", _ReturnAddress(), hr); return hr;
}
extern "C" HRESULT WINAPI Own_CreateDXGIFactory1(REFIID r, void** o) {
    Startup(); static auto f = (PFN_CF)RealProc("CreateDXGIFactory1");
    HRESULT hr = f ? f(r, o) : E_FAIL; LogFactory("CreateDXGIFactory1", _ReturnAddress(), hr); return hr;
}
extern "C" HRESULT WINAPI Own_CreateDXGIFactory2(UINT fl, REFIID r, void** o) {
    Startup(); static auto f = (PFN_CF2)RealProc("CreateDXGIFactory2");
    HRESULT hr = f ? f(fl, r, o) : E_FAIL; LogFactory("CreateDXGIFactory2", _ReturnAddress(), hr); return hr;
}
#endif

// ---------------------------------------------------------------------------------------------------------------
static DWORD WINAPI StartThread(void*) { Startup(); return 0; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        // Startup runs on its own thread (after the loader lock is released), or earlier on the first export call.
        CloseHandle(CreateThread(nullptr, 0, StartThread, nullptr, 0, nullptr));
    } else if (reason == DLL_PROCESS_DETACH) {
        LOGI("process detach (%s) after %lus", reserved ? "process exit" : "FreeLibrary", (GetTickCount() - g_startTick) / 1000);
        xrb::LogFlush();
    }
    return TRUE;
}
