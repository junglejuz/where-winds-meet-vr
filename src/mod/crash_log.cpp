// Logs fatal exceptions (code, faulting module+offset, unwound call stack) to wwmvr.log. Does not handle them.
#include <windows.h>
#include <psapi.h>
#include <atomic>
#include <cstdio>
#include "log.h"

namespace so6vr {
namespace {
std::atomic<int> g_count{0};
void Where(uintptr_t a, char* out, size_t n) {
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a), &mod) && mod) {
        char name[64] = "?"; GetModuleBaseNameA(GetCurrentProcess(), mod, name, sizeof(name));
        snprintf(out, n, "%s+%llx", name, (unsigned long long)(a - reinterpret_cast<uintptr_t>(mod)));
    } else snprintf(out, n, "%llx", (unsigned long long)a);
}
LONG CALLBACK Handler(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != 0xC0000409 && code != EXCEPTION_PRIV_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    if (g_count.fetch_add(1) >= 6) return EXCEPTION_CONTINUE_SEARCH;
    char line[2048]; char w[96];
    Where(reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress), w, sizeof(w));
    int len = snprintf(line, sizeof(line), "EXCEPTION 0x%08lx at %s thread %lu", code, w, GetCurrentThreadId());
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        len += snprintf(line + len, sizeof(line) - len, " (%s %llx)", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                        (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    len += snprintf(line + len, sizeof(line) - len, " stack:");
    CONTEXT c = *ep->ContextRecord;
    for (int i = 0; i < 20 && c.Rip && len < (int)sizeof(line) - 100; ++i) {
        Where(c.Rip, w, sizeof(w));
        len += snprintf(line + len, sizeof(line) - len, " %s", w);
        DWORD64 base = 0;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
        if (!f) { c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp); c.Rsp += 8; continue; }
        void* hd = nullptr; DWORD64 ef = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &hd, &ef, nullptr);
    }
    LOGE("%s", line);
    return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace
void InstallCrashLog() { AddVectoredExceptionHandler(1, Handler); }
} // namespace so6vr
