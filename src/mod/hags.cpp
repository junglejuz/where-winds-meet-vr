// Is Windows' "Hardware-accelerated GPU scheduling" (HAGS) on?
// With it on, NVIDIA's frame generation plugin (sl.dlss_g.dll) stays loaded in the game and takes over the swap
// chain, even with frame generation switched off in the game. The game then draws its final picture into the
// plugin's buffers, the mod's UI split and right-eye capture see nothing: no depth (both eyes the same picture) and
// the HUD inside the eye pictures (tester's report of 2026-12-04, solved by switching HAGS off).
// Two sources: the display kernel (what is in effect) and the registry (what is set; in effect after a restart).
#include <windows.h>
#include "log.h"

namespace so6vr {
namespace {
typedef UINT D3DKMT_HANDLE_;
struct KmtOpenFromGdi { WCHAR DeviceName[32]; D3DKMT_HANDLE_ hAdapter; LUID AdapterLuid; UINT VidPnSourceId; };
struct KmtQueryInfo { D3DKMT_HANDLE_ hAdapter; UINT Type; VOID* pPrivateDriverData; UINT PrivateDriverDataSize; };
struct KmtClose { D3DKMT_HANDLE_ hAdapter; };
const UINT kWddm27Caps = 70;   // KMTQAITYPE_WDDM_2_7_CAPS: bit 0 HwSchSupported, bit 1 HwSchEnabled, bit 2 HwSchEnabledByDefault
}

// 1 = on, 0 = off, -1 = could not tell. Logs what it found.
int HagsState() {
    int kernel = -1; UINT caps = 0;
    if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
        auto open = (LONG(WINAPI*)(KmtOpenFromGdi*))GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName");
        auto query = (LONG(WINAPI*)(KmtQueryInfo*))GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
        auto close = (LONG(WINAPI*)(KmtClose*))GetProcAddress(gdi, "D3DKMTCloseAdapter");
        if (open && query && close) {
            DISPLAY_DEVICEW dd{}; dd.cb = sizeof(dd);
            for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
                if (!(dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) continue;
                KmtOpenFromGdi o{}; wcsncpy_s(o.DeviceName, dd.DeviceName, _TRUNCATE);
                if (open(&o) == 0) {
                    KmtQueryInfo q{}; q.hAdapter = o.hAdapter; q.Type = kWddm27Caps; q.pPrivateDriverData = &caps; q.PrivateDriverDataSize = sizeof(caps);
                    if (query(&q) == 0) kernel = (caps & 2) ? 1 : 0;
                    KmtClose c{o.hAdapter}; close(&c);
                }
                break;
            }
        }
    }
    int reg = -1; DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS) reg = v == 2 ? 1 : v == 1 ? 0 : -1;
    const bool plugin = GetModuleHandleW(L"sl.dlss_g.dll") != nullptr;
    const int state = kernel >= 0 ? kernel : reg;
    LOGI("HAGS (hardware-accelerated GPU scheduling): %s | display kernel says %s (caps 0x%x), registry HwSchMode %s, frame generation plugin sl.dlss_g.dll %s",
         state == 1 ? "ON" : state == 0 ? "off" : "unknown", kernel == 1 ? "on" : kernel == 0 ? "off" : "nothing", caps,
         reg == 1 ? "2 (on)" : reg == 0 ? "1 (off)" : "not set", plugin ? "loaded" : "not loaded");
    return state;
}
} // namespace so6vr
