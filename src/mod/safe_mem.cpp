// Guarded memory reads: a wrong offset must log a failure, not crash the game.
#include <windows.h>
#include <cstring>
#include <cstdint>
#include "safe_mem.h"

namespace so6vr {

// No access violation may ever be raised, not even a handled one: Where Winds Meet's crash handler sees the
// first-chance exception and closes the game (settings-menu crash, headset test 4). So ask the OS first.
static bool Accessible(const void* p, size_t n, bool write) {
    const uint8_t* q = static_cast<const uint8_t*>(p); const uint8_t* end = q + n;
    if (reinterpret_cast<uintptr_t>(p) < 0x10000 || end < q) return false;
    while (q < end) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(q, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        DWORD pr = mi.Protect & 0xff;
        bool w = pr == PAGE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY;
        bool r = w || pr == PAGE_READONLY || pr == PAGE_EXECUTE_READ;
        if (write ? !w : !r) return false;
        q = static_cast<const uint8_t*>(mi.BaseAddress) + mi.RegionSize;
    }
    return true;
}

bool SafeRead(void* dst, const void* src, size_t n) {
    if (!src || !Accessible(src, n, false)) return false;
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWrite(void* dst, const void* src, size_t n) {
    if (!dst || !Accessible(dst, n, true)) return false;
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace so6vr
