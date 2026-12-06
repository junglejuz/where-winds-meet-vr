// Stall report: when the game has not presented a frame for a while, the headset thread writes into the log where the
// render thread is (its call stack as module+offset), and the stacks of all other threads that are inside the mod.
// Why: 0.10.40 froze twice at 60 - 66 % of the world load on the user's PC; the log just stopped on the render thread
// with no error, while the headset thread ran on. A stack says whether the game or one of the mod's hooks is waiting,
// and on what.
// The thread is suspended only while its addresses are collected (no locks taken, nothing logged meanwhile).
#include <windows.h>
#include <tlhelp32.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include "log.h"

namespace so6vr {
namespace {
std::atomic<ULONGLONG> g_lastPresent{0};
std::atomic<DWORD> g_presentTid{0};
std::atomic<uint64_t> g_presents{0};
const int kMaxFrames = 48;

int Walk(HANDLE th, DWORD64* out) {
    CONTEXT c; memset(&c, 0, sizeof(c)); c.ContextFlags = CONTEXT_FULL;
    if (SuspendThread(th) == (DWORD)-1) return 0;
    int n = 0;
    if (GetThreadContext(th, &c)) {
        while (n < kMaxFrames && c.Rip) {
            out[n++] = c.Rip;
            DWORD64 base = 0; PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
            if (!f) { if (!c.Rsp || IsBadReadPtr((void*)c.Rsp, 8)) break; c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; continue; }   // leaf
            void* hd = nullptr; DWORD64 est = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &hd, &est, nullptr);
        }
    }
    ResumeThread(th);
    return n;
}
void Name(DWORD64 a, char* buf, size_t size, HMODULE* modOut) {
    HMODULE m = nullptr; *modOut = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) && m) {
        wchar_t p[MAX_PATH] = {}; GetModuleFileNameW(m, p, MAX_PATH); const wchar_t* s = wcsrchr(p, L'\\'); s = s ? s + 1 : p;
        snprintf(buf, size, "%ls+0x%llx", s, (unsigned long long)(a - (DWORD64)m)); *modOut = m;
    } else snprintf(buf, size, "0x%llx", (unsigned long long)a);
}
void Report(DWORD tid, const char* what, HMODULE self, bool onlyIfInMod) {
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!th) { if (!onlyIfInMod) LOGW("stall: thread %lu cannot be opened (%lu)", tid, GetLastError()); return; }
    DWORD64 a[kMaxFrames]; int n = Walk(th, a); CloseHandle(th);
    char line[3600]; size_t l = 0; bool inMod = false;
    for (int i = 0; i < n && l + 80 < sizeof(line); ++i) {
        char nm[160]; HMODULE m; Name(a[i], nm, sizeof(nm), &m); if (m == self) inMod = true;
        l += snprintf(line + l, sizeof(line) - l, "%s%s", i ? " < " : "", nm);
    }
    if (onlyIfInMod && !inMod) return;
    LOGW("stall: %s thread %lu, %d frames (innermost first): %s", what, tid, n, n ? line : "(no stack)");
}
}

// Render thread, at the start of every Present.
void StallNotePresent() { g_lastPresent.store(GetTickCount64(), std::memory_order_relaxed); g_presentTid.store(GetCurrentThreadId(), std::memory_order_relaxed); g_presents.fetch_add(1, std::memory_order_relaxed); }

// Headset thread, every headset frame.
void StallCheck() {
    static ULONGLONG reportedFor = 0; static int reports = 0;
    const ULONGLONG last = g_lastPresent.load(std::memory_order_relaxed), now = GetTickCount64();
    if (!last || g_presents.load(std::memory_order_relaxed) < 200) return;   // not before the game presents steadily
    if (reportedFor != last) { if (reports && reportedFor) LOGI("stall: the game presents again"); reportedFor = 0; reports = 0; }
    const ULONGLONG gone = now - last;
    static const ULONGLONG at[] = { 5000, 12000, 30000 };
    if (reports >= 3 || gone < at[reports]) return;
    reportedFor = last; reports++;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&StallCheck, &self);
    const DWORD rt = g_presentTid.load(), me = GetCurrentThreadId();
    LOGW("stall: no frame presented for %.1f s (report %d of 3). Call stacks follow: the render thread, then every other thread that is inside the mod (dxgi.dll).", gone / 1000.0, reports);
    Report(rt, "RENDER", self, false);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te; te.dwSize = sizeof(te); const DWORD pid = GetCurrentProcessId(); int k = 0;
        if (Thread32First(snap, &te)) do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == rt || te.th32ThreadID == me) continue;
            if (++k > 400) break;
            Report(te.th32ThreadID, "other", self, true);
        } while (Thread32Next(snap, &te));
        CloseHandle(snap);
    }
    LOGW("stall: end of report %d", reports);
}
} // namespace so6vr
