#include <windows.h>
#include <d3d11.h>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <unordered_map>
#include <map>
#include "wwm_probe.h"
#include "config.h"
#include "log.h"
#include "mod_paths.h"
#include "hook_util.h"
#include <d3d11_1.h>

namespace so6vr {
volatile bool g_probeTrace = false;
int g_traceFrameAtSec = 0;   // config
int g_cameraSearch = 0;      // config

namespace {
std::mutex g_m;
std::string g_out;
struct CtxRec { std::vector<std::string> ops; std::string lastOp; int rep = 0; };
std::unordered_map<ID3D11DeviceContext*, CtxRec> g_ctx;            // ops per context since its last Finish
std::unordered_map<ID3D11CommandList*, std::vector<std::string>> g_lists;
std::vector<std::pair<ID3D11CommandList*, int>> g_execOrder;       // (list, frame) executed on the immediate context
std::map<std::pair<ID3D11DeviceContext*, ID3D11Resource*>, void*> g_maps;
std::vector<uint8_t> g_cb;                                         // CB dump: [u32 listSeq? ctxIdx][u32 opIdx][u32 bytes][data]
std::unordered_map<ID3D11DeviceContext*, int> g_ctxIdx;
int g_frameNo = 0;
std::string g_lastOp; int g_lastRep = 0;
int g_opIdx = 0;
int g_defOps[8] = {};
DWORD g_traceThread = 0;
uint64_t g_startTick = 0;
bool g_done = false, g_armed = false;
float g_viewFound[16]; bool g_haveView = false; char g_viewHow[128];
float g_projFound[16]; bool g_haveProj = false;

void Emit(const std::string& s) {
    if (s == g_lastOp) { g_lastRep++; return; }
    if (g_lastRep) { char b[64]; snprintf(b, sizeof(b), "      (x%d more)\n", g_lastRep); g_out += b; }
    g_lastRep = 0; g_lastOp = s;
    char b[32]; snprintf(b, sizeof(b), "%5d ", g_opIdx++);
    g_out += b; g_out += s; g_out += "\n";
}

std::string TexDesc(ID3D11Resource* r) {
    if (!r) return "null";
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
    char b[160];
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        snprintf(b, sizeof(b), "tex %p %ux%u fmt %d arr %u mips %u bind %x", (void*)r, d.Width, d.Height, d.Format, d.ArraySize, d.MipLevels, d.BindFlags);
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
        snprintf(b, sizeof(b), "buf %p %u bytes bind %x", (void*)r, d.ByteWidth, d.BindFlags);
    } else snprintf(b, sizeof(b), "res %p dim %d", (void*)r, dim);
    return b;
}

bool Near(float a, float b, float e = 2e-3f) { return fabsf(a - b) < e; }
// rotation part orthonormal given element accessor
bool Ortho(const float* m, bool rows) {
    auto at = [&](int i, int j) { return rows ? m[i * 4 + j] : m[j * 4 + i]; };
    for (int i = 0; i < 3; ++i) {
        float l = at(i, 0) * at(i, 0) + at(i, 1) * at(i, 1) + at(i, 2) * at(i, 2);
        if (!Near(l, 1.0f, 1e-2f)) return false;
        for (int k = i + 1; k < 3; ++k) {
            float d = at(i, 0) * at(k, 0) + at(i, 1) * at(k, 1) + at(i, 2) * at(k, 2);
            if (!Near(d, 0.0f, 1e-2f)) return false;
        }
    }
    return true;
}
// 0 none, 1 view (translation in row 3: m[12..14]), 2 view (translation in column 3: m[3],m[7],m[11])
int IsView(const float* m) {
    for (int i = 0; i < 16; ++i) if (!std::isfinite(m[i])) return 0;
    if (!Near(m[15], 1.0f)) return 0;
    bool any = false; for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) if (fabsf(m[i * 4 + j]) > 0.05f && i != j) any = true;
    if (!any) return 0;   // skip identity-like
    if (Near(m[3], 0) && Near(m[7], 0) && Near(m[11], 0) && Ortho(m, true)) return 1;
    if (Near(m[12], 0) && Near(m[13], 0) && Near(m[14], 0) && Ortho(m, true)) return 2;
    return 0;
}
// perspective projection: 1 = D3D row-vector (m[11] = +-1, m[15] = 0), 2 = transposed (m[14] = +-1)
int IsProj(const float* m) {
    for (int i = 0; i < 16; ++i) if (!std::isfinite(m[i])) return 0;
    if (!(m[0] > 0.05f && m[5] > 0.05f && m[0] < 20 && m[5] < 20) || !Near(m[15], 0.0f)) return 0;
    if (!Near(m[1], 0) || !Near(m[4], 0)) return 0;
    if (Near(fabsf(m[11]), 1.0f) && Near(m[3], 0) && Near(m[7], 0) && Near(m[12], 0) && Near(m[13], 0)) return 1;
    if (Near(fabsf(m[14]), 1.0f) && Near(m[12], 0) && Near(m[13], 0) && Near(m[3], 0) && Near(m[7], 0)) return 2;
    return 0;
}
std::string M(const float* m) { char b[400]; snprintf(b, sizeof(b), "[%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]",
    m[0],m[1],m[2],m[3],m[4],m[5],m[6],m[7],m[8],m[9],m[10],m[11],m[12],m[13],m[14],m[15]); return b; }

// ---- RTTI at runtime ----
uintptr_t g_base = 0, g_imgSize = 0;
template <class T> bool Rd(uintptr_t a, T& v) { SIZE_T n = 0; return ReadProcessMemory(GetCurrentProcess(), (void*)a, &v, sizeof(T), &n) && n == sizeof(T); }
std::string ClassOfVtable(uintptr_t vt) {
    uintptr_t col = 0;
    if (vt < g_base || vt >= g_base + g_imgSize || !Rd(vt - 8, col) || col < g_base || col >= g_base + g_imgSize) return "";
    uint32_t c[6];
    if (!Rd(col, c) || c[0] != 1 || c[5] != uint32_t(col - g_base)) return "";
    char name[160] = {};
    SIZE_T n = 0; ReadProcessMemory(GetCurrentProcess(), (void*)(g_base + c[3] + 16), name, sizeof(name) - 1, &n);
    char b[200]; snprintf(b, sizeof(b), "%s (+%x)", name, c[1]); return b;
}
// nearest preceding vtable pointer within 0x1000 bytes
std::string Owner(uintptr_t a) {
    for (uintptr_t p = (a & ~7ull); p + 0x1000 > a && p > 0x10000; p -= 8) {
        uintptr_t q = 0; if (!Rd(p, q)) break;
        std::string c = ClassOfVtable(q);
        if (!c.empty()) { char b[300]; snprintf(b, sizeof(b), "object %p field +0x%llx: %s", (void*)p, (unsigned long long)(a - p), c.c_str()); return b; }
    }
    return "no vtable within 0x1000";
}

DWORD WINAPI SearchThread(void*) {
    std::string out = "\n==== camera search: view matrix " + std::string(g_viewHow) + "\n";
    float key[16]; memcpy(key, g_viewFound, 64);
    // search for the rotation rows in both layouts: rows (m0..m2) and the transposed first column
    float rowA[3] = { key[0], key[1], key[2] };
    float rowT[3] = { key[0], key[4], key[8] };
    std::vector<uint8_t> buf(1 << 20);
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t a = (uintptr_t)si.lpMinimumApplicationAddress;
    int hits = 0; uint64_t scanned = 0;
    while (a < (uintptr_t)si.lpMaximumApplicationAddress && hits < 60) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        uintptr_t rb = (uintptr_t)mbi.BaseAddress, re = rb + mbi.RegionSize;
        bool rw = mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)) && !(mbi.Protect & PAGE_GUARD) &&
                  (mbi.Type == MEM_PRIVATE || (mbi.Type == MEM_IMAGE && rb >= g_base && rb < g_base + g_imgSize));
        if (rw) {
            for (uintptr_t p = rb; p < re && hits < 60; p += buf.size()) {
                SIZE_T want = (re - p) < buf.size() ? (re - p) : buf.size(), got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), (void*)p, buf.data(), want, &got) || got < 64) continue;
                scanned += got;
                for (SIZE_T o = 0; o + 64 <= got; o += 4) {
                    const float* f = reinterpret_cast<const float*>(buf.data() + o);
                    bool A = memcmp(f, rowA, 12) == 0 && memcmp(f + 4, key + 4, 12) == 0;
                    bool T = !A && memcmp(f, rowT, 12) == 0 && Near(f[4], key[1], 1e-6f) && Near(f[5], key[5], 1e-6f);
                    if (A || T) {
                        uintptr_t addr = p + o;
                        char b[200]; snprintf(b, sizeof(b), "  hit %p (%s) region %p type %lx: ", (void*)addr, A ? "same layout" : "transposed", (void*)rb, mbi.Type);
                        out += b; out += Owner(addr); out += "\n    "; out += M(f); out += "\n";
                        hits++;
                    }
                }
            }
        }
        a = re;
    }
    char b[160]; snprintf(b, sizeof(b), "==== search done: %d hits, %llu MB scanned\n", hits, (unsigned long long)(scanned >> 20));
    out += b;
    FILE* f = _wfopen((ModDir() + L"\\wwm_trace.txt").c_str(), L"ab");
    if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
    LOGI("camera search: %d hits (wwm_trace.txt)", hits);
    return 0;
}


void CtxEmit(ID3D11DeviceContext* c, const std::string& s) {
    CtxRec& r = g_ctx[c];
    if (s == r.lastOp) { r.rep++; return; }
    if (r.rep) { r.ops.push_back("      (x" + std::to_string(r.rep) + " more)"); r.rep = 0; }
    r.lastOp = s; r.ops.push_back(s);
}
int CtxIndex(ID3D11DeviceContext* c) { auto it = g_ctxIdx.find(c); if (it != g_ctxIdx.end()) return it->second; int n = (int)g_ctxIdx.size(); g_ctxIdx[c] = n; return n; }

void WriteTrace() {
    std::string out = "==== WWM frame trace: command lists executed in the traced frame, in order\n";
    int li = 0;
    for (auto& e : g_execOrder) {
        if (e.second != 1) continue;
        out += "---- ExecuteCommandList #" + std::to_string(li++) + " list " + std::to_string((uintptr_t)e.first) + "\n";
        auto it = g_lists.find(e.first);
        if (it == g_lists.end()) { out += "   (recording not captured)\n"; continue; }
        int k = 0;
        for (auto& op : it->second) { char b[16]; snprintf(b, sizeof(b), "%5d ", k++); out += b; out += op; out += "\n"; }
    }
    out += "---- immediate-context calls of the traced frame (trace thread)\n" + g_out;
    for (auto& kv : g_ctx) {
        out += "---- calls not in a finished list: context " + std::to_string((uintptr_t)kv.first) + " (#" + std::to_string(CtxIndex(kv.first)) + ")\n";
        int k = 0;
        for (auto& op : kv.second.ops) { if (k >= 600) { out += "   ...\n"; break; } char bb[16]; snprintf(bb, sizeof(bb), "%5d ", k++); out += bb; out += op; out += "\n"; }
    }
    char b[200]; snprintf(b, sizeof(b), "==== %zu lists recorded, %zu executions, CB dump %zu bytes\n", g_lists.size(), g_execOrder.size(), g_cb.size());
    out += b;
    FILE* f = _wfopen((ModDir() + L"\\wwm_trace.txt").c_str(), L"wb");
    if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
    f = _wfopen((ModDir() + L"\\wwm_cbdump.bin").c_str(), L"wb");
    if (f) { fwrite(g_cb.data(), 1, g_cb.size(), f); fclose(f); }
}
} // namespace

void ProbeOnPresent() {
    if (g_traceFrameAtSec <= 0 || g_done) return;
    if (!g_startTick) {
        g_startTick = GetTickCount64();
        g_base = (uintptr_t)GetModuleHandleW(nullptr);
        auto dos = (IMAGE_DOS_HEADER*)g_base; auto nt = (IMAGE_NT_HEADERS64*)(g_base + dos->e_lfanew); g_imgSize = nt->OptionalHeader.SizeOfImage;
    }
    std::lock_guard<std::mutex> lk(g_m);
    if (g_probeTrace) {
        g_frameNo++;
        if (g_frameNo == 1) { g_out.clear(); g_opIdx = 0; return; }   // frame 1 = the traced frame starts now
        g_probeTrace = false; g_done = true;
        Emit("Present"); Emit("");
        WriteTrace();
        LOGI("frame trace written (%zu lists, view %d, proj %d)", g_lists.size(), g_haveView, g_haveProj);
        if (g_cameraSearch && g_haveView) CloseHandle(CreateThread(nullptr, 0, SearchThread, nullptr, 0, nullptr));
        g_ctx.clear(); g_lists.clear(); g_cb.clear(); g_cb.shrink_to_fit();
        return;
    }
    if (!g_armed && GetTickCount64() - g_startTick >= uint64_t(g_traceFrameAtSec) * 1000) {
        g_armed = true; g_probeTrace = true; g_frameNo = 0; g_traceThread = GetCurrentThreadId();
    }
}

void ProbeMap(ID3D11DeviceContext* c, ID3D11Resource* r, void* ptr, int type) {
    if (!g_probeTrace) return;
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
    unsigned bytes = 0, bind = 0;
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) { D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d); bytes = d.ByteWidth; bind = d.BindFlags; }
    std::lock_guard<std::mutex> lk(g_m);
    g_maps[{ c, r }] = ptr;
    if (bind & D3D11_BIND_CONSTANT_BUFFER) {
        char b[128]; snprintf(b, sizeof(b), "Map(type %d, t%lu) CB %p %u bytes", type, GetCurrentThreadId(), (void*)r, bytes);
        g_ctx[c].lastOp.clear(); CtxEmit(c, b);
    }
}
void ProbeUnmap(ID3D11DeviceContext* c, ID3D11Resource* r) {
    if (!g_probeTrace) return;
    void* ptr = nullptr;
    { std::lock_guard<std::mutex> lk(g_m); auto it = g_maps.find({ c, r }); if (it == g_maps.end()) return; ptr = it->second; g_maps.erase(it); }
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER || !ptr) { ProbeOp(c, "Unmap(texture)", r); return; }
    D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    char how[64]; snprintf(how, sizeof(how), "%s(t%lu)", (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? "Unmap CB" : "Map buffer", GetCurrentThreadId());
    ProbeCB(c, r, ptr, d.ByteWidth, how);
}

void ProbeCB(ID3D11DeviceContext* c, ID3D11Resource* r, const void* data, unsigned bytes, const char* how) {
    if (!g_probeTrace || !data) return;
    std::lock_guard<std::mutex> lk(g_m);
    if (!g_probeTrace) return;
    std::string s = std::string(how) + " " + TexDesc(r);
    const float* f = static_cast<const float*>(data);
    std::string mats;
    bool isCB = strstr(how, "CB") != nullptr;
    if (isCB) for (unsigned o = 0; o + 64 <= bytes && o < 16384; o += 16) {
        int v = IsView(f + o / 4), p = IsProj(f + o / 4);
        if (v || p) {
            char b[64]; snprintf(b, sizeof(b), " %s%d@%u", v ? "V" : "P", v ? v : p, o); mats += b;
            if (v && !g_haveView) { memcpy(g_viewFound, f + o / 4, 64); g_haveView = true; snprintf(g_viewHow, sizeof(g_viewHow), "%s %u-byte CB at offset %u (layout %d)", how, bytes, o, v); }
            if (p && !g_haveProj) { memcpy(g_projFound, f + o / 4, 64); g_haveProj = true; }
        }
    }
    int ci = CtxIndex(c);
    CtxRec& rec = g_ctx[c];
    int opi = (int)rec.ops.size();
    if (isCB && bytes <= 65536 && g_cb.size() + bytes < (96u << 20)) {
        uint32_t h[4] = { uint32_t(ci), uint32_t(opi), bytes, uint32_t(g_frameNo) };
        g_cb.insert(g_cb.end(), (uint8_t*)h, (uint8_t*)h + 16);
        g_cb.insert(g_cb.end(), (const uint8_t*)data, (const uint8_t*)data + bytes);
        s += " [cb#" + std::to_string(ci) + "." + std::to_string(opi) + "]";
    }
    rec.lastOp.clear();
    CtxEmit(c, s + (mats.empty() ? "" : "  matrices:" + mats));
}

void ProbeOp(ID3D11DeviceContext* c, const char* op, ID3D11Resource* a, ID3D11Resource* b) {
    if (!g_probeTrace) return;
    std::string s = op;
    if (a) s += " " + TexDesc(a);
    if (b) s += " <- " + TexDesc(b);
    std::lock_guard<std::mutex> lk(g_m);
    if (!g_probeTrace) return;
    CtxEmit(c, s);
    if (GetCurrentThreadId() == g_traceThread && g_frameNo == 1) Emit(s);
}

void ProbeRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (!g_probeTrace) return;
    std::string s = "OMSetRenderTargets n=" + std::to_string(n);
    for (UINT i = 0; i < n && i < 4; ++i) {
        ID3D11Resource* r = nullptr; if (rtv && rtv[i]) rtv[i]->GetResource(&r);
        s += " rt" + std::to_string(i) + "=" + TexDesc(r); if (r) r->Release();
    }
    if (dsv) { ID3D11Resource* r = nullptr; dsv->GetResource(&r); s += " ds=" + TexDesc(r); if (r) r->Release(); }
    std::lock_guard<std::mutex> lk(g_m);
    if (g_probeTrace) CtxEmit(c, s);
}

void ProbeFinish(ID3D11DeviceContext* c, ID3D11CommandList* cl) {
    if (!g_probeTrace || !cl) return;
    std::lock_guard<std::mutex> lk(g_m);
    CtxRec& r = g_ctx[c];
    if (r.rep) { r.ops.push_back("      (x" + std::to_string(r.rep) + " more)"); r.rep = 0; }
    r.ops.insert(r.ops.begin(), "(recorded on deferred context #" + std::to_string(CtxIndex(c)) + ", thread " + std::to_string(GetCurrentThreadId()) + ")");
    g_lists[cl] = std::move(r.ops);
    g_ctx.erase(c);
}
void ProbeExecute(ID3D11DeviceContext* c, ID3D11CommandList* cl) {
    if (!g_probeTrace) return;
    std::lock_guard<std::mutex> lk(g_m);
    g_execOrder.push_back({ cl, g_frameNo });
    if (g_frameNo == 1) Emit("ExecuteCommandList " + std::to_string((uintptr_t)cl));
}

// ---- extra diagnostic hooks ----
namespace {
using PFN_SetCB = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
using PFN_SetCB1 = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
using PFN_Upd1 = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT, UINT);
void CbBind(ID3D11DeviceContext* c, const char* st, UINT s0, UINT n, ID3D11Buffer* const* b, const UINT* first, const UINT* num) {
    std::string s = std::string(st) + " slot " + std::to_string(s0) + ":";
    for (UINT i = 0; i < n && i < 8; ++i) {
        if (!b || !b[i]) { s += " null"; continue; }
        D3D11_BUFFER_DESC d; b[i]->GetDesc(&d);
        char t[96]; snprintf(t, sizeof(t), " %p(%u%s)", (void*)b[i], d.ByteWidth, d.Usage == D3D11_USAGE_DYNAMIC ? " dyn" : "");
        s += t;
        if (first && num) { snprintf(t, sizeof(t), "[+%u x%u]", first[i] * 16, num[i] * 16); s += t; }
    }
    ProbeOp(c, s.c_str());
}
template <int K> struct XH {
    static inline PFN_SetCB oVS, oPS, oCS; static inline PFN_SetCB1 oVS1, oPS1, oCS1; static inline PFN_Upd1 oU1;
    static void STDMETHODCALLTYPE VS(ID3D11DeviceContext* c, UINT s0, UINT n, ID3D11Buffer* const* b) { if (g_probeTrace) CbBind(c, "VSSetConstantBuffers", s0, n, b, nullptr, nullptr); oVS(c, s0, n, b); }
    static void STDMETHODCALLTYPE PS(ID3D11DeviceContext* c, UINT s0, UINT n, ID3D11Buffer* const* b) { if (g_probeTrace) CbBind(c, "PSSetConstantBuffers", s0, n, b, nullptr, nullptr); oPS(c, s0, n, b); }
    static void STDMETHODCALLTYPE CS(ID3D11DeviceContext* c, UINT s0, UINT n, ID3D11Buffer* const* b) { if (g_probeTrace) CbBind(c, "CSSetConstantBuffers", s0, n, b, nullptr, nullptr); oCS(c, s0, n, b); }
    static void STDMETHODCALLTYPE VS1(ID3D11DeviceContext1* c, UINT s0, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k) { if (g_probeTrace) CbBind(c, "VSSetConstantBuffers1", s0, n, b, f, k); oVS1(c, s0, n, b, f, k); }
    static void STDMETHODCALLTYPE PS1(ID3D11DeviceContext1* c, UINT s0, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k) { if (g_probeTrace) CbBind(c, "PSSetConstantBuffers1", s0, n, b, f, k); oPS1(c, s0, n, b, f, k); }
    static void STDMETHODCALLTYPE CS1(ID3D11DeviceContext1* c, UINT s0, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k) { if (g_probeTrace) CbBind(c, "CSSetConstantBuffers1", s0, n, b, f, k); oCS1(c, s0, n, b, f, k); }
    static void STDMETHODCALLTYPE U1(ID3D11DeviceContext1* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data, UINT rp, UINT dp, UINT fl) {
        if (g_probeTrace && data) {
            D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) { D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
                char how[64]; snprintf(how, sizeof(how), "UpdateSubresource1 %s off %u flags %u", (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? "CB" : "buf", box ? box->left : 0, fl);
                ProbeCB(c, r, data, box ? (box->right - box->left) : d.ByteWidth, how); }
            else ProbeOp(c, "UpdateSubresource1(texture)", r);
        }
        oU1(c, r, sub, box, data, rp, dp, fl);
    }
    static void Install(ID3D11DeviceContext* c) {
        HookEx(VtableEntry(c, 7), (void*)VS, (void**)&oVS, K ? "probe Def VSSetConstantBuffers" : "probe Imm VSSetConstantBuffers");
        HookEx(VtableEntry(c, 16), (void*)PS, (void**)&oPS, K ? "probe Def PSSetConstantBuffers" : "probe Imm PSSetConstantBuffers");
        HookEx(VtableEntry(c, 71), (void*)CS, (void**)&oCS, K ? "probe Def CSSetConstantBuffers" : "probe Imm CSSetConstantBuffers");
        ID3D11DeviceContext1* c1 = nullptr;
        if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) && c1) {
            HookEx(VtableEntry(c1, 116), (void*)U1, (void**)&oU1, K ? "probe Def UpdateSubresource1" : "probe Imm UpdateSubresource1");
            HookEx(VtableEntry(c1, 119), (void*)VS1, (void**)&oVS1, K ? "probe Def VSSetConstantBuffers1" : "probe Imm VSSetConstantBuffers1");
            HookEx(VtableEntry(c1, 123), (void*)PS1, (void**)&oPS1, K ? "probe Def PSSetConstantBuffers1" : "probe Imm PSSetConstantBuffers1");
            HookEx(VtableEntry(c1, 124), (void*)CS1, (void**)&oCS1, K ? "probe Def CSSetConstantBuffers1" : "probe Imm CSSetConstantBuffers1");
            c1->Release();
        }
    }
};
} // namespace

void ProbeInstallExtra(ID3D11DeviceContext* imm, ID3D11DeviceContext* def) {
    if (g_traceFrameAtSec <= 0) return;
    XH<0>::Install(imm);
    XH<1>::Install(def);   // entries sharing code with the immediate context report AlreadyHooked and stay on XH<0>
}
} // namespace so6vr
