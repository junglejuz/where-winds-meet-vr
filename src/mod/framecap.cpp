// Frame cap for the alternate-eye modes (AFR, Stereo Rebuild).
// Why (user's PC, RTX 5090, 0.10.41 log): in these modes the game ran free at 105 - 120 fps and the GPU sat at 98 %. The
// headset thread then got its frames to the runtime at only 45 a second (225 headset frames per 5 s; SteamVR throttled
// the app to half rate, "headset refresh: 45.0 Hz" 244 times in the log) - so the panel said 110 fps and fpsVR 37 - 46,
// and it was less smooth than it should be. In Native the game makes 42 - 46 fps at 80 % GPU and the headset thread
// keeps its 90. More game frames than the headset shows are worth nothing: the game is held to the headset's refresh
// rate, which leaves the GPU room for the headset thread.
// Config FrameCap: 1 (default) = alternate-eye modes at the headset's refresh rate, 0 = off, N >= 20 = N fps.
#include <windows.h>
#include <atomic>
#include "config.h"
#include "log.h"

namespace so6vr {
int g_frameCap = 1;
int g_hudDepth = 1;   // HudDepthStencil (dx12_bridge.cpp, UI redirect): test switch, 0 = without the game's depth-stencil
extern int g_afr;
double XrNativePeriodMs();   // xr_runtime.cpp: the headset's shortest display period seen (0 = not known yet)

// Render thread, in Present after the mod's work, before the system's Present.
void FrameCapWait() {
    static LARGE_INTEGER freq{}, next{}; static HANDLE timer = nullptr; static bool tried = false; static uint64_t waits = 0, frames = 0; static double waited = 0; static DWORD rep = 0;
    if (!g_frameCap || !g_afr || g_config.activeMode != Config::Native) { next.QuadPart = 0; return; }
    double ms = g_frameCap >= 20 ? 1000.0 / g_frameCap : XrNativePeriodMs();
    if (!(ms >= 2.0 && ms <= 50.0)) return;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    if (!tried) { tried = true; timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* high resolution */, TIMER_ALL_ACCESS); }
    const LONGLONG step = LONGLONG(ms * 0.001 * double(freq.QuadPart));
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    frames++;
    if (!next.QuadPart || now.QuadPart - next.QuadPart > 4 * step) next.QuadPart = now.QuadPart;   // start, or far behind: no catching up
    if (next.QuadPart > now.QuadPart) {
        const double w = double(next.QuadPart - now.QuadPart) * 1000.0 / double(freq.QuadPart);
        waits++; waited += w;
        if (timer && w > 0.6) { LARGE_INTEGER due; due.QuadPart = -LONGLONG((w - 0.4) * 10000.0); if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 60); }
        else if (!timer && w > 2.5) Sleep(DWORD(w - 1.5));
        for (;;) { QueryPerformanceCounter(&now); if (now.QuadPart >= next.QuadPart) break; YieldProcessor(); }
    }
    next.QuadPart += step;
    const DWORD t = GetTickCount();
    if (t - rep >= 5000) { rep = t; if (frames) LOGI("frame cap: alternate-eye frames held to %.1f a second (FrameCap %d): %llu of %llu frames waited, %.2f ms each on average", 1000.0 / ms, g_frameCap, (unsigned long long)waits, (unsigned long long)frames, waits ? waited / waits : 0.0); waits = frames = 0; waited = 0; }
}
} // namespace so6vr
