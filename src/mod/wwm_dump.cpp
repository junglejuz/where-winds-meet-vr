#include <windows.h>
#include <cstdio>
#include <string>
#include <vector>
#include "wwm_dump.h"
#include "config.h"
#include "log.h"
#include "mod_paths.h"

namespace so6vr {
int g_dumpExeAfterSec = 0;   // set by config.cpp

namespace {
DWORD WINAPI DumpThread(void*) {
    Sleep(DWORD(g_dumpExeAfterSec) * 1000);
    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    IMAGE_DOS_HEADER dos{}; IMAGE_NT_HEADERS64 nt{};
    SIZE_T got = 0;
    HANDLE self = GetCurrentProcess();
    if (!ReadProcessMemory(self, base, &dos, sizeof(dos), &got) ||
        !ReadProcessMemory(self, base + dos.e_lfanew, &nt, sizeof(nt), &got)) { LOGE("dump: cannot read headers"); return 0; }
    SIZE_T size = nt.OptionalHeader.SizeOfImage;
    std::vector<BYTE> img(size, 0);
    SIZE_T okBytes = 0, regions = 0, skipped = 0;
    std::string index;
    char line[256];
    for (SIZE_T off = 0; off < size;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(base + off, &mbi, sizeof(mbi))) break;
        SIZE_T end = (BYTE*)mbi.BaseAddress + mbi.RegionSize - base;
        if (end > size) end = size;
        bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
        snprintf(line, sizeof(line), "%08zx-%08zx state %lx protect %lx %s\n", off, end, mbi.State, mbi.Protect, readable ? "" : "SKIP");
        index += line; regions++;
        if (readable) {
            for (SIZE_T p = off; p < end; p += 0x1000) {
                SIZE_T n = (end - p) < 0x1000 ? (end - p) : 0x1000;
                if (ReadProcessMemory(self, base + p, img.data() + p, n, &got)) okBytes += got; else skipped += n;
            }
        } else skipped += end - off;
        off = end;
    }
    std::wstring path = ModDir() + L"\\wwm_dump.bin";
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (f) { fwrite(img.data(), 1, img.size(), f); fclose(f); }
    f = _wfopen((ModDir() + L"\\wwm_dump.txt").c_str(), L"wb");
    if (f) { fprintf(f, "base %p size %zx entry %lx\n", base, size, nt.OptionalHeader.AddressOfEntryPoint); fwrite(index.data(), 1, index.size(), f); fclose(f); }
    LOGI("dump: wrote %zu MB image (%zu MB read, %zu MB skipped, %zu regions) to wwm_dump.bin", size >> 20, okBytes >> 20, skipped >> 20, regions);
    return 0;
}
} // namespace

void DumpInstall() {
    if (g_dumpExeAfterSec > 0) {
        LOGI("dump: wwm.exe image will be written %d s after start", g_dumpExeAfterSec);
        CloseHandle(CreateThread(nullptr, 0, DumpThread, nullptr, 0, nullptr));
    }
}
} // namespace so6vr
