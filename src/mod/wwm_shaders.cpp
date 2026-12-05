// Where Winds Meet: pixel shader dump (config ShaderDump=1). Writes the disassembly of every pixel shader that can
// discard pixels to %LOCALAPPDATA%\WWMVR\shaders\<hash>.txt, to find the game's stipple fade of objects next to the
// camera (they slide across the view with every head movement in the headset).
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_set>
#include <vector>
#include <cmath>
#include <cstdlib>
#include "log.h"
#include "hook_util.h"
#include "mod_paths.h"
namespace so6vr {
int g_shaderDump = 0;
// The game fades objects that stand between its third-person camera and the player (and objects next to the camera)
// with a stipple: every pixel shader of world geometry ends its fade with
//     noise = frac(52.9829189 * frac(dot(pixel.xy, (0.06711056, 0.00583715))))
//     if (cParameter2.x - noise * sign(cParameter2.x) < 0) discard;        (Batch constant, offset 240)
// On a monitor that is a see-through trunk. In the headset those half-drawn trunks and leaves hang 0.3-1 m in front
// of the face and slide across the ground and against the far trees with every head movement ("shadows that move
// with the headset"; the same slabs are there without the mod, test 106). HideFadedObjects=1 turns the noise into
// the constant FadeCutoff: an object is drawn solid while its fade value is at least the cutoff and not at all below.
int g_hideFaded = 1; float g_fadeCutoff = 0.9f;
namespace {
typedef HRESULT(STDMETHODCALLTYPE* CreatePS_t)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
CreatePS_t o_CreatePS = nullptr;
std::mutex g_mx; std::unordered_set<uint64_t> g_seen; uint64_t g_total = 0, g_written = 0;
typedef HRESULT(WINAPI* Disasm_t)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**);
Disasm_t g_disasm = nullptr; bool g_tried = false;
uint64_t Fnv(const void* p, size_t n) { uint64_t h = 1469598103934665603ull; const uint8_t* b = (const uint8_t*)p; for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; } return h; }
bool LoadDisasm() {
    if (!g_tried) { g_tried = true; HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll"); if (m) g_disasm = (Disasm_t)GetProcAddress(m, "D3DDisassemble"); CreateDirectoryW((ModDir() + L"\\shaders").c_str(), nullptr); LOGI("shaders: disassembler %s", g_disasm ? "ready" : "MISSING"); }
    return g_disasm != nullptr;
}
// DXBC container checksum: MD5 over everything after the first 20 bytes with a non-standard last block.
void Md5Block(uint32_t s[4], const uint8_t* p) {
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391 };
    static const int R[64] = { 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20, 4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21 };
    uint32_t w[16]; memcpy(w, p, 64);
    uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f; int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        uint32_t t = a + f + K[i] + w[g];
        a = d; d = c; c = b; b = b + ((t << R[i]) | (t >> (32 - R[i])));
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d;
}
void DxbcChecksum(const uint8_t* data, size_t size, uint32_t out[4]) {
    const uint8_t* p = data + 20; size_t len = size - 20;
    uint32_t s[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
    size_t full = len / 64, left = len % 64;
    for (size_t i = 0; i < full; ++i) Md5Block(s, p + i * 64);
    const uint8_t* rest = p + full * 64;
    uint32_t bits = (uint32_t)(len * 8), bits2 = (bits >> 2) | 1;
    uint8_t blk[64];
    if (left >= 56) {
        memset(blk, 0, 64); memcpy(blk, rest, left); blk[left] = 0x80; Md5Block(s, blk);
        memset(blk, 0, 64); memcpy(blk, &bits, 4); memcpy(blk + 60, &bits2, 4); Md5Block(s, blk);
    } else {
        memset(blk, 0, 64); memcpy(blk, &bits, 4); memcpy(blk + 4, rest, left); blk[4 + left] = 0x80; memcpy(blk + 60, &bits2, 4); Md5Block(s, blk);
    }
    memcpy(out, s, 16);
}
uint64_t s_fadeSeen = 0, s_fadePatched = 0, s_fadeMixed = 0, s_fadeNoBin = 0, s_fadeFail = 0; bool g_sumBad = false, g_sumChecked = false, g_sampleSaved = false;
// Text side: every "dp2 r, v0.xyxx, l(0.067111, 0.005837, ..)" must lead to a discard that tests cParameter2.x only.
int FadeUses(const std::string& t) {
    size_t q = t.find(" cParameter2;"); if (q == std::string::npos) return 0;
    size_t o = t.find("Offset:", q); if (o == std::string::npos || o - q > 80) return 0;
    int off = atoi(t.c_str() + o + 7); if (off <= 0 || off % 16) return 0;
    char want[32]; snprintf(want, sizeof(want), "cb0[%d].x", off / 16);
    int uses = 0; size_t pos = 0;
    for (;;) {
        size_t k = t.find("l(0.067111, 0.005837", pos); if (k == std::string::npos) break;
        pos = k + 10;
        size_t ls = t.rfind('\n', k); ls = ls == std::string::npos ? 0 : ls + 1;
        std::string line = t.substr(ls, k - ls);
        if (line.find("dp2 r") == std::string::npos) return -1;
        if (line.find(", v0.xy") == std::string::npos) continue;      // jittered position: shadow filtering etc.
        size_t e = k; bool ok = false, found = false;
        for (int n = 0; n < 16; ++n) {
            size_t ne = t.find('\n', e); if (ne == std::string::npos) break;
            size_t nn = t.find('\n', ne + 1); if (nn == std::string::npos) nn = t.size();
            std::string ln = t.substr(ne + 1, nn - ne - 1);
            if (ln.find("discard") != std::string::npos) { ok = found; break; }
            for (size_t c = ln.find("cb"); c != std::string::npos; c = ln.find("cb", c + 2)) {
                if (ln.compare(c, strlen(want), want) != 0) return -1;
                found = true;
            }
            e = ne + 1;
        }
        if (!ok) return -1;
        uses++;
    }
    return uses;
}
// Binary side: zero the dot product's constants and turn "mul r, r, l(52.98)" into "add r, r, l(cutoff)".
int FadePatch(std::vector<uint8_t>& b) {
    uint32_t* w = (uint32_t*)b.data(); size_t n = b.size() / 4; int done = 0;
    for (size_t i = 8; i + 16 < n; ++i) {
        float f0, f1; memcpy(&f0, &w[i], 4); memcpy(&f1, &w[i + 1], 4);
        if (!(f0 > 0.06711f && f0 < 0.067112f && f1 > 0.005836f && f1 < 0.005838f) || w[i + 2] || w[i + 3] || w[i - 1] != 0x00004002) continue;
        if (((w[i - 3] >> 12) & 0xff) != 1 || w[i - 2] != 0) continue;                 // source 0 must be input register v0
        if ((w[i - 6] & 0x7ff) != 0x0f) return -1;                                      // dp2
        size_t m = 0;
        for (size_t j = i + 4; j < i + 24 && j < n; ++j) { float v; memcpy(&v, &w[j], 4); if (v > 52.98f && v < 52.99f && w[j - 1] == 0x00004001) { m = j; break; } }
        if (!m || (w[m - 6] & 0x7ff) != 0x38 || ((w[m - 6] >> 24) & 0x7f) != 7) return -1;   // mul, 7 tokens
        w[i] = 0; w[i + 1] = 0;
        w[m - 6] &= ~0x7ffu;                                                             // add
        memcpy(&w[m], &g_fadeCutoff, 4);
        done++;
    }
    return done;
}
bool FadeVariant(const void* code, SIZE_T len, std::vector<uint8_t>& out) {
    if (len < 64 || memcmp(code, "DXBC", 4) != 0 || g_sumBad) return false;
    const uint8_t* c = (const uint8_t*)code; bool cand = false;
    for (size_t i = 32; i + 8 <= len; i += 4) { float f0, f1; memcpy(&f0, c + i, 4); if (f0 > 0.06711f && f0 < 0.067112f) { memcpy(&f1, c + i + 4, 4); if (f1 > 0.005836f && f1 < 0.005838f) { cand = true; break; } } }
    if (!cand) return false;
    std::lock_guard<std::mutex> lk(g_mx);
    s_fadeSeen++;
    if (!g_sumChecked) {
        g_sumChecked = true; uint32_t sum[4]; DxbcChecksum(c, len, sum);
        g_sumBad = memcmp(sum, c + 4, 16) != 0;
        LOGI("shaders: container checksum routine %s (stored %08x %08x, computed %08x %08x)", g_sumBad ? "DOES NOT MATCH - fade patch off" : "verified", *(const uint32_t*)(c + 4), *(const uint32_t*)(c + 8), sum[0], sum[1]);
        if (g_sumBad) { FILE* f = _wfopen((ModDir() + L"\\shader_sample.bin").c_str(), L"wb"); if (f) { fwrite(code, 1, len, f); fclose(f); } return false; }
    }
    if (!LoadDisasm()) return false;
    ID3DBlob* blob = nullptr;
    if (FAILED(g_disasm(code, len, 0, nullptr, &blob)) || !blob) return false;
    std::string t((const char*)blob->GetBufferPointer(), blob->GetBufferSize()); blob->Release();
    int uses = FadeUses(t);
    if (uses <= 0) { if (uses < 0) s_fadeMixed++; return false; }
    out.assign(c, c + len);
    int done = FadePatch(out);
    if (done != uses) { s_fadeNoBin++; if (s_fadeNoBin <= 3) LOGW("shaders: fade found %d times in the listing but %d in the code - left alone", uses, done); return false; }
    uint32_t sum[4]; DxbcChecksum(out.data(), out.size(), sum); memcpy(out.data() + 4, sum, 16);
    return true;
}
HRESULT STDMETHODCALLTYPE hk_CreatePS(ID3D11Device* d, const void* code, SIZE_T len, ID3D11ClassLinkage* l, ID3D11PixelShader** out) {
    if (g_hideFaded && code && out) {
        std::vector<uint8_t> v;
        if (FadeVariant(code, len, v)) {
            HRESULT h2 = o_CreatePS(d, v.data(), v.size(), l, out);
            std::lock_guard<std::mutex> lk(g_mx);
            if (SUCCEEDED(h2)) { s_fadePatched++; if (s_fadePatched == 1 || s_fadePatched % 400 == 0) LOGI("shaders: stipple fade replaced by a cutoff at %.2f in %llu pixel shaders (%llu candidates, %llu mixed with material alpha, %llu not matched, %llu refused)", g_fadeCutoff, (unsigned long long)s_fadePatched, (unsigned long long)s_fadeSeen, (unsigned long long)s_fadeMixed, (unsigned long long)s_fadeNoBin, (unsigned long long)s_fadeFail); return h2; }
            s_fadeFail++; if (s_fadeFail <= 3) LOGW("shaders: patched pixel shader refused (0x%08lx) - using the original", h2);
        }
    }
    HRESULT hr = o_CreatePS(d, code, len, l, out);
    if (g_shaderDump == 1 && code && len > 32 && SUCCEEDED(hr)) {
        uint64_t h = Fnv(code, len);
        std::lock_guard<std::mutex> lk(g_mx);
        g_total++;
        if (g_seen.insert(h).second) {
            LoadDisasm();
            ID3DBlob* b = nullptr;
            if (g_disasm && SUCCEEDED(g_disasm(code, len, 0, nullptr, &b)) && b) {
                const char* t = (const char*)b->GetBufferPointer(); size_t n = b->GetBufferSize();
                std::string s(t, n);
                if (s.find("discard") != std::string::npos) {
                    wchar_t name[64]; swprintf(name, 64, L"\\shaders\\%016llx.txt", (unsigned long long)h);
                    FILE* f = _wfopen((ModDir() + name).c_str(), L"wb");
                    if (f) { fwrite(s.data(), 1, strnlen(s.data(), s.size()), f); fclose(f); g_written++; }
                }
                b->Release();
            }
            if (g_seen.size() % 500 == 0) LOGI("shader dump: %zu distinct pixel shaders (%llu created), %llu with discard written", g_seen.size(), (unsigned long long)g_total, (unsigned long long)g_written);
        }
    }
    return hr;
}
// ShaderDump = 2: listings of the vertex shaders that use wind / player / camera constants (vegetation), to
// %LOCALAPPDATA%\WWMVR\vshaders\ - to see how grass builds its blades.
typedef HRESULT(STDMETHODCALLTYPE* CreateVS_t)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
CreateVS_t o_CreateVS = nullptr;
HRESULT STDMETHODCALLTYPE hk_CreateVS(ID3D11Device* d, const void* code, SIZE_T len, ID3D11ClassLinkage* l, ID3D11VertexShader** out) {
    HRESULT hr = o_CreateVS(d, code, len, l, out);
    if (g_shaderDump == 2 && code && len > 32 && SUCCEEDED(hr)) {
        uint64_t h = Fnv(code, len);
        std::lock_guard<std::mutex> lk(g_mx);
        static std::unordered_set<uint64_t> seen; static uint64_t wrote = 0;
        if (seen.insert(h).second && LoadDisasm()) {
            CreateDirectoryW((ModDir() + L"\\vshaders").c_str(), nullptr);
            ID3DBlob* b = nullptr;
            if (SUCCEEDED(g_disasm(code, len, 0, nullptr, &b)) && b) {
                std::string s((const char*)b->GetBufferPointer(), b->GetBufferSize());
                if (s.find("WindParam") != std::string::npos || s.find("PlayerPos") != std::string::npos) {
                    wchar_t name[64]; swprintf(name, 64, L"\\vshaders\\%016llx.txt", (unsigned long long)h);
                    FILE* f = _wfopen((ModDir() + name).c_str(), L"wb");
                    if (f) { fwrite(s.data(), 1, strnlen(s.data(), s.size()), f); fclose(f); wrote++; }
                }
                b->Release();
            }
            if (seen.size() % 500 == 0) LOGI("shader dump: %zu distinct vertex shaders, %llu written", seen.size(), (unsigned long long)wrote);
        }
    }
    return hr;
}
}
void WwmShaderHook(ID3D11Device* dev) {
    if ((!g_shaderDump && !g_hideFaded) || o_CreatePS) return;
    Hook(VtableEntry(dev, 15), (void*)hk_CreatePS, (void**)&o_CreatePS, "Device::CreatePixelShader");
    if (g_shaderDump == 2) Hook(VtableEntry(dev, 12), (void*)hk_CreateVS, (void**)&o_CreateVS, "Device::CreateVertexShader");
}
void WwmShaderReport() { std::lock_guard<std::mutex> lk(g_mx);
    if (g_hideFaded) LOGI("shaders: stipple fade replaced by a cutoff at %.2f in %llu pixel shaders (%llu candidates, %llu mixed with material alpha, %llu not matched, %llu refused)", g_fadeCutoff, (unsigned long long)s_fadePatched, (unsigned long long)s_fadeSeen, (unsigned long long)s_fadeMixed, (unsigned long long)s_fadeNoBin, (unsigned long long)s_fadeFail);
    if (g_shaderDump) LOGI("shader dump: %zu distinct pixel shaders (%llu created), %llu with discard written", g_seen.size(), (unsigned long long)g_total, (unsigned long long)g_written); }
}
