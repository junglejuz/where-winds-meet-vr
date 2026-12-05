// WWM HUD layer.
// The game's last command list draws the finished scene into its composite target F (the first draw into F of
// that recording) and then all UI into F. While that list is being RECORDED (deferred context, worker thread)
// every later bind of F as RT0 is replaced by our HUD target, which is cleared to transparent at the first such
// bind. The redirect and the clear are part of the recorded list, so the stereo replay does the same. Result: F
// holds the scene only (both eyes are clean) and the HUD target holds the UI with premultiplied colour (UI blends
// over transparent black), which goes to the headset as its own quad layer.
#include <windows.h>
#include <d3d11_1.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>
#include <cstdio>
#include <algorithm>
#include "config.h"
#include "log.h"
#include "mod_paths.h"
#include "wwm_hud.h"
#include "wwm_history.h"
#include <d3dcompiler.h>

namespace so6vr {
ID3D11Resource* StereoFinalTarget();   // wwm_stereo.cpp
extern std::wstring g_dumpTag; extern int g_dumpStep; std::wstring DumpBase();

namespace {
struct Rec { bool known = false, deferred = false, curF = false, curHud = false, blend = false; ID3D11RenderTargetView* fRtv = nullptr; };
std::mutex g_mx;
thread_local std::unordered_map<ID3D11DeviceContext*, Rec> t_rec;   // a list is recorded on one thread at a time
ID3D11Texture2D* g_tex = nullptr;          // UI target (same size/format as F)
ID3D11RenderTargetView* g_rtv = nullptr;
ID3D11Texture2D* g_snap = nullptr;         // this frame's UI, copied before the stereo replay redraws g_tex
ID3D11Resource* g_texFor = nullptr;        // the F it was made for
std::atomic<uint64_t> s_redirects{0}, s_frameRedirects{0}, s_hudFrames{0}, s_draws{0}, s_frames{0};
bool g_on = false;

ID3D11Resource* Rt0(UINT n, ID3D11RenderTargetView* const* r) {
    if (n < 1 || !r || !r[0]) return nullptr;
    ID3D11Resource* res = nullptr; r[0]->GetResource(&res);
    if (res) res->Release();   // identity only
    return res;
}

bool EnsureTarget(ID3D11DeviceContext* c, ID3D11Resource* f) {
    if (g_tex && g_texFor == f) return true;
    ID3D11Device* dev = nullptr; c->GetDevice(&dev);
    if (!dev) return false;
    D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(f)->GetDesc(&d);
    d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc = {1, 0}; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; d.CPUAccessFlags = 0; d.MiscFlags = 0;
    ID3D11Texture2D* t = nullptr; ID3D11RenderTargetView* v = nullptr; ID3D11Texture2D* s = nullptr;
    bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &t)) && SUCCEEDED(dev->CreateRenderTargetView(t, nullptr, &v)) &&
              SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &s));
    dev->Release();
    if (!ok) { if (t) t->Release(); if (v) v->Release(); if (s) s->Release(); LOGE("hud: target creation failed"); return false; }
    // Old ones may still be referenced by recorded lists: keep them alive (only happens on a resize).
    g_tex = t; g_rtv = v; g_snap = s; g_texFor = f;
    HistExclude(t);
    LOGI("hud: UI target %ux%u format %d", d.Width, d.Height, d.Format);
    return true;
}
} // namespace

void WwmHudConfigure() {
    g_on = g_config.hudLayer && g_config.activeMode == Config::Native;
    LOGI("hud: UI redirect %s", g_on ? "on (UI goes to its own layer)" : "off");
}
bool WwmHudOn() { return g_on; }

// 0.9.9: which draws into F are UI is decided PER DRAW by the blend state, not per bind:
//   - alpha-blended draw into F  -> UI target (rebinding just before the draw, inside the recorded list)
//   - opaque draw into F         -> F (scene composite, the blurred backdrop of the game menu)
// The old rule ("every bind of F after the first draw into F of the same list") only fitted the in-world frame:
// with the game menu open the HUD and the menu are recorded in lists of their own and went into both eye images
// (headset test 4: "menu is not on the HUD layer"; test 083). The UI target is cleared once per frame on the
// immediate context after Present (WwmHudClear), no longer inside a list: several lists draw UI now.
thread_local bool t_inHud = false;
bool WwmHudOnSetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const*& r, ID3D11RenderTargetView** scratch) {
    if (!g_on || t_inHud) return false;
    ID3D11Resource* f = StereoFinalTarget();
    if (!f) return false;
    Rec& s = t_rec[c];
    if (!s.known) { s.known = true; s.deferred = c->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED; }
    if (!s.deferred) return false;      // the game records its UI on worker threads; never touch the immediate context
    ID3D11Resource* rt = Rt0(n, r);
    s.curF = rt == f; s.curHud = false;
    return false;
}
ID3D11RenderTargetView* WwmHudRtv() { return g_rtv; }

void WwmHudOnSetBlend(ID3D11DeviceContext* c, ID3D11BlendState* bs) {
    if (!g_on) return;
    bool on = false;
    if (bs) {
        D3D11_BLEND_DESC d; bs->GetDesc(&d);
        const auto& t = d.RenderTarget[0];
        on = t.BlendEnable && !(t.SrcBlend == D3D11_BLEND_ONE && t.DestBlend == D3D11_BLEND_ZERO);
    }
    t_rec[c].blend = on;
}

void WwmHudBeforeDraw(ID3D11DeviceContext* c) {
    if (!g_on) return;
    auto it = t_rec.find(c);
    if (it == t_rec.end()) return;
    Rec& s = it->second;
    if (!s.deferred || !s.curF || s.blend == s.curHud) return;
    ID3D11Resource* f = StereoFinalTarget();
    if (!f) return;
    ID3D11RenderTargetView* cur[8] = {}; ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(8, cur, &dsv);
    UINT n = 0; for (UINT i = 0; i < 8; ++i) if (cur[i]) n = i + 1;
    bool ok = n > 0;
    ID3D11RenderTargetView* fRtv = nullptr;
    if (ok && s.blend) {
        { std::lock_guard<std::mutex> lk(g_mx); ok = EnsureTarget(c, f); }
        if (ok) { if (s.fRtv) s.fRtv->Release(); s.fRtv = cur[0]; s.fRtv->AddRef(); cur[0]->Release(); cur[0] = g_rtv; g_rtv->AddRef(); }
    } else if (ok) {
        ok = s.fRtv != nullptr;
        if (ok) { cur[0]->Release(); cur[0] = s.fRtv; s.fRtv->AddRef(); }
    }
    if (ok) {
        t_inHud = true; c->OMSetRenderTargets(n, cur, dsv); t_inHud = false;
        s.curHud = s.blend;
        if (s.curHud) { s_redirects++; s_frameRedirects++; }
    }
    for (UINT i = 0; i < 8; ++i) if (cur[i]) cur[i]->Release();
    if (dsv) dsv->Release();
}

void WwmHudAfterDraw(ID3D11DeviceContext* c) {
    if (!g_on) return;
    auto it = t_rec.find(c);
    if (it == t_rec.end() || !it->second.deferred) return;
    if (it->second.curHud) s_draws++;
}

void WwmHudClear(ID3D11DeviceContext* ctx) {
    if (!g_on || !g_rtv) return;
    static const FLOAT z[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(g_rtv, z);
}

void WwmHudOnFinish(ID3D11DeviceContext* c) {
    if (!g_on) return;
    auto it = t_rec.find(c);
    if (it != t_rec.end()) { if (it->second.fRtv) it->second.fRtv->Release(); t_rec.erase(it); }
}

// Present, before the stereo replay: keep this frame's UI.
bool g_uiThisFrame = false;
bool WwmHudBeginPresent() { g_uiThisFrame = g_on && s_frameRedirects.exchange(0) > 0 && g_tex; return g_uiThisFrame; }
ID3D11Texture2D* WwmHudTakeFrame(ID3D11DeviceContext* ctx) {
    s_frames++;
    if (!g_uiThisFrame) return nullptr;
    ctx->CopyResource(g_snap, g_tex);
    s_hudFrames++;
    return g_snap;
}

void WwmHudDump(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (!g_snap) { LOGI("hud: no UI image to dump"); return; }
    D3D11_TEXTURE2D_DESC d; g_snap->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return;
    ctx->CopyResource(st, g_snap);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) { st->Release(); return; }
    std::vector<uint8_t> img(size_t(d.Width) * d.Height * 4);
    for (UINT y = 0; y < d.Height; ++y) memcpy(&img[size_t(y) * d.Width * 4], (uint8_t*)m.pData + size_t(y) * m.RowPitch, d.Width * 4);
    ctx->Unmap(st, 0); st->Release();
    bool bgr = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    // two images: colour (as stored = premultiplied) and alpha (grey)
    for (int k = 0; k < 2; ++k) {
        std::wstring path = DumpBase() + g_dumpTag + (k ? L"hud_alpha.bmp" : L"hud_color.bmp");
        FILE* f = _wfopen(path.c_str(), L"wb");
        if (!f) continue;
        UINT st2 = g_dumpStep < 1 ? 1 : UINT(g_dumpStep), ow = d.Width / st2, oh = d.Height / st2;
        uint32_t rowB = (ow * 3 + 3) & ~3u, size = 54 + rowB * oh;
        uint8_t h[54] = {'B', 'M'}; memcpy(h + 2, &size, 4); uint32_t off = 54, hs = 40; memcpy(h + 10, &off, 4); memcpy(h + 14, &hs, 4);
        int32_t w = ow, hh = oh; memcpy(h + 18, &w, 4); memcpy(h + 22, &hh, 4); uint16_t pl = 1, bpp = 24; memcpy(h + 26, &pl, 2); memcpy(h + 28, &bpp, 2);
        fwrite(h, 1, 54, f);
        std::vector<uint8_t> row(rowB, 0);
        for (int y = int(oh) - 1; y >= 0; --y) {
            const uint8_t* s0 = &img[size_t(y) * st2 * d.Width * 4];
            for (UINT x = 0; x < ow; ++x) {
                const uint8_t* s = s0 + size_t(x) * st2 * 4;
                if (k) { row[x * 3] = row[x * 3 + 1] = row[x * 3 + 2] = s[3]; }
                else { row[x * 3 + 0] = s[bgr ? 0 : 2]; row[x * 3 + 1] = s[1]; row[x * 3 + 2] = s[bgr ? 2 : 0]; }
            }
            fwrite(row.data(), 1, rowB, f);
        }
        fclose(f);
    }
    uint64_t covered = 0, colourNoAlpha = 0, alphaOver = 0; double sumA = 0;
    for (size_t i = 0; i < img.size(); i += 4) {
        int mx = std::max(img[i], std::max(img[i + 1], img[i + 2])), a = img[i + 3];
        if (a > 0) covered++;
        if (mx > 16 && a == 0) colourNoAlpha++;
        if (mx > a + 8) alphaOver++;
        sumA += a;
    }
    size_t px = img.size() / 4;
    LOGI("hud: UI image written (hud_color.bmp / hud_alpha.bmp): %.1f%% covered, mean alpha %.1f, colour without alpha %.2f%%, colour above alpha %.2f%%",
         100.0 * covered / px, sumA / px, 100.0 * colourNoAlpha / px, 100.0 * alphaOver / px);
}

// ---- HUD back over F for the monitor and for frames that are not shown in stereo ----
namespace {
const char* kBlit = R"(
Texture2D t : register(t0);
SamplerState s : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vsMain(uint id : SV_VertexID) { V o; float2 uv = float2((id << 1) & 2, id & 2); o.uv = uv; o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
float4 psMain(V i) : SV_Target { return t.SampleLevel(s, i.uv, 0); }
)";
ID3D11VertexShader* g_vs = nullptr; ID3D11PixelShader* g_ps = nullptr; ID3D11BlendState* g_blend = nullptr;
ID3D11SamplerState* g_samp = nullptr; ID3D11RasterizerState* g_rs = nullptr; ID3DDeviceContextState* g_dcs = nullptr;
ID3D11ShaderResourceView* g_srvTex = nullptr; ID3D11ShaderResourceView* g_srvSnap = nullptr; ID3D11Texture2D* g_srvFor = nullptr;
ID3D11RenderTargetView* g_fRtv = nullptr; ID3D11Resource* g_fRtvFor = nullptr;
bool g_blitFailed = false;
std::atomic<uint64_t> s_composites{0};
bool EnsureBlit(ID3D11Device* dev) {
    if (g_dcs) return true;
    if (g_blitFailed) return false;
    g_blitFailed = true;
    ID3D11Device1* dev1 = nullptr; dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1);
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = comp ? (pD3DCompile)GetProcAddress(comp, "D3DCompile") : nullptr;
    ID3DBlob *vsb = nullptr, *psb = nullptr;
    bool ok = dev1 && compile;
    ok = ok && SUCCEEDED(compile(kBlit, strlen(kBlit), "wwmhud", nullptr, nullptr, "vsMain", "vs_5_0", 0, 0, &vsb, nullptr));
    ok = ok && SUCCEEDED(compile(kBlit, strlen(kBlit), "wwmhud", nullptr, nullptr, "psMain", "ps_5_0", 0, 0, &psb, nullptr));
    ok = ok && SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_vs));
    ok = ok && SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_ps));
    if (vsb) vsb->Release(); if (psb) psb->Release();
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO; bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE; bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ok = ok && SUCCEEDED(dev->CreateBlendState(&bd, &g_blend));
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    ok = ok && SUCCEEDED(dev->CreateSamplerState(&sd, &g_samp));
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &g_rs));
    if (ok) {
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), chosen{};
        ok = SUCCEEDED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &g_dcs));
    }
    if (dev1) dev1->Release();
    if (!ok) { LOGW("hud: desktop composite unavailable"); return false; }
    g_blitFailed = false;
    return true;
}
} // namespace

void WwmHudReleaseRefs() { if (g_fRtv) { g_fRtv->Release(); g_fRtv = nullptr; } g_fRtvFor = nullptr; }

// Present (immediate context, game state preserved via a separate device context state): UI over F.
void WwmHudComposite(ID3D11DeviceContext* ctx, bool useSnap) {
    if (!g_on || !g_config.hudOnDesktop || !g_tex) return;
    ID3D11Resource* f = StereoFinalTarget();
    if (!f || f != g_texFor) return;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
    if (!dev) return;
    bool ok = EnsureBlit(dev);
    if (ok && g_srvFor != g_tex) {
        if (g_srvTex) g_srvTex->Release(); if (g_srvSnap) g_srvSnap->Release(); g_srvTex = g_srvSnap = nullptr;
        ok = SUCCEEDED(dev->CreateShaderResourceView(g_tex, nullptr, &g_srvTex)) && SUCCEEDED(dev->CreateShaderResourceView(g_snap, nullptr, &g_srvSnap));
        g_srvFor = g_tex;
    }
    if (ok && g_fRtvFor != f) {
        if (g_fRtv) g_fRtv->Release(); g_fRtv = nullptr;
        ok = SUCCEEDED(dev->CreateRenderTargetView(f, nullptr, &g_fRtv));
        g_fRtvFor = f;
    }
    dev->Release();
    if (!ok || !g_fRtv) return;
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1)) || !c1) return;
    ID3DDeviceContextState* prev = nullptr;
    c1->SwapDeviceContextState(g_dcs, &prev);
    D3D11_TEXTURE2D_DESC hd; g_tex->GetDesc(&hd);
    D3D11_VIEWPORT vp{0, 0, float(hd.Width), float(hd.Height), 0, 1};
    ctx->OMSetRenderTargets(1, &g_fRtv, nullptr);
    ctx->OMSetBlendState(g_blend, nullptr, 0xffffffff);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(g_rs);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(g_vs, nullptr, 0);
    ctx->PSSetShader(g_ps, nullptr, 0);
    ID3D11ShaderResourceView* hs = useSnap ? g_srvSnap : g_srvTex;
    ctx->PSSetShaderResources(0, 1, &hs);
    ctx->PSSetSamplers(0, 1, &g_samp);
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    c1->SwapDeviceContextState(prev, nullptr);
    if (prev) prev->Release();
    c1->Release();
    s_composites++;
}

void WwmHudReport(char* buf, size_t size) {
    snprintf(buf, size, "hud: %s, last interval: %llu frames published with UI, %llu redirected binds, %llu UI draws, %llu desktop composites",
             g_on ? "on" : "off", (unsigned long long)s_hudFrames.exchange(0), (unsigned long long)s_redirects.exchange(0),
             (unsigned long long)s_draws.exchange(0), (unsigned long long)s_composites.exchange(0));
}
} // namespace so6vr
