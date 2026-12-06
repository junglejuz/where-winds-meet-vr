// Foveated DLSS - see fovdlss.h. Own implementation (public NGX SDK parameter names / interface layout).
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <algorithm>
#include <cmath>
#include <vector>
#include "fovdlss.h"
#include "log.h"   // the mod's logger (LOGI / LOGW / LOGE)

namespace fovdlss {

// (the mod does not link d3d12.lib: the function is taken from the loaded d3d12.dll)
static HRESULT SerializeRS(const D3D12_ROOT_SIGNATURE_DESC* d, D3D_ROOT_SIGNATURE_VERSION v, ID3DBlob** b, ID3DBlob** e) {
    typedef HRESULT(WINAPI* PFN)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    HMODULE m = GetModuleHandleW(L"d3d12.dll"); PFN f = m ? (PFN)GetProcAddress(m, "D3D12SerializeRootSignature") : nullptr;
    return f ? f(d, v, b, e) : E_FAIL;
}

// NVSDK_NGX_Parameter (DLSS SDK nvsdk_ngx_params.h, public). Same declaration -> same vtable as the SDK's.
struct NgxParam {
    virtual void Set(const char*, unsigned long long) = 0;
    virtual void Set(const char*, float) = 0;
    virtual void Set(const char*, double) = 0;
    virtual void Set(const char*, unsigned int) = 0;
    virtual void Set(const char*, int) = 0;
    virtual void Set(const char*, ID3D11Resource*) = 0;
    virtual void Set(const char*, ID3D12Resource*) = 0;
    virtual void Set(const char*, void*) = 0;
    virtual unsigned Get(const char*, unsigned long long*) const = 0;
    virtual unsigned Get(const char*, float*) const = 0;
    virtual unsigned Get(const char*, double*) const = 0;
    virtual unsigned Get(const char*, unsigned int*) const = 0;
    virtual unsigned Get(const char*, int*) const = 0;
    virtual unsigned Get(const char*, ID3D11Resource**) const = 0;
    virtual unsigned Get(const char*, ID3D12Resource**) const = 0;
    virtual unsigned Get(const char*, void**) const = 0;
    virtual void Reset() = 0;
};
struct NgxHandle { unsigned id; };
static bool Ok(unsigned r) { return (r & 0xFFF00000u) != 0xBAD00000u; }
static unsigned GetUI(const NgxParam* p, const char* n, unsigned def = 0) {
    unsigned v = 0; if (p && Ok(p->Get(n, &v))) return v;
    int i = 0; if (p && Ok(p->Get(n, &i))) return (unsigned)i;
    return def;
}
static float GetF(const NgxParam* p, const char* n, float def = 0) { float v = 0; return (p && Ok(p->Get(n, &v))) ? v : def; }
static bool Has(const NgxParam* p, const char* n) { unsigned v; return p && Ok(p->Get(n, &v)); }

typedef unsigned(__cdecl* PFN_Create)(ID3D12GraphicsCommandList*, unsigned, NgxParam*, NgxHandle**);
typedef unsigned(__cdecl* PFN_Eval)(ID3D12GraphicsCommandList*, const NgxHandle*, NgxParam*, void*);
static PFN_Create o_Create; static PFN_Eval o_Eval, o_EvalC;

static std::mutex g_mu;
static Config g_cfg;
static float g_center[2][2] = {{0.5f, 0.5f}, {0.5f, 0.5f}};
static std::unordered_map<unsigned, unsigned> g_feature;   // handle id -> feature id (1 = DLSS-SR), create flags in high bits
static std::unordered_map<unsigned, unsigned> g_flags, g_quality;
// FF16 (Streamline 2.4): the evaluate's parameter block carries OutWidth / OutHeight = the render size (log of
// Nov 5: "of 1456x1211" with a 4368x3632 output -> picture in the top-left quadrant). The output size the feature
// was created with is kept per handle and used instead when the evaluate's value is not larger than the input.
static std::unordered_map<unsigned, unsigned> g_createOutW, g_createOutH;
static thread_local int t_eye = -1;
static std::atomic<unsigned> g_lastRW{0}, g_lastRH{0};
bool LastRenderSize(unsigned& w, unsigned& h) { w = g_lastRW.load(); h = g_lastRH.load(); return w && h; }
static std::atomic<uint64_t> s_eval{0}, s_cropped{0}, s_skipped{0}, s_moved{0};
static std::atomic<bool> g_logged{false};

static const unsigned kSR = 1;              // NVSDK_NGX_Feature_SuperSampling
static const unsigned kMVLowRes = 1u << 1;  // NVSDK_NGX_DLSS_Feature_Flags_MVLowRes

void SetConfig(const Config& c) {
    std::lock_guard<std::mutex> l(g_mu);
    bool changed = c.enabled != g_cfg.enabled || c.width != g_cfg.width || c.height != g_cfg.height;
    g_cfg = c;
    if (changed) LOGI("fovdlss: %s, centre %.2f x %.2f of each eye", c.enabled ? "ON" : "off", c.width, c.height);
}
void SetEyeCenter(int eye, float u, float v) { if (eye < 0 || eye > 1) return; std::lock_guard<std::mutex> l(g_mu); g_center[eye][0] = u; g_center[eye][1] = v; }
void SetThreadEye(int eye) { t_eye = eye; }
static thread_local bool t_twoPass = false;   // this evaluate belongs to a two-pass (native stereo) frame: a shadow list exists
void SetThreadTwoPass(bool on) { t_twoPass = on; }

static unsigned __cdecl Hk_Create(ID3D12GraphicsCommandList* cl, unsigned feature, NgxParam* p, NgxHandle** out) {
    unsigned r = o_Create(cl, feature, p, out);
    if (Ok(r) && out && *out) {
        std::lock_guard<std::mutex> l(g_mu);
        g_feature[(*out)->id] = feature;
        g_flags[(*out)->id] = GetUI(p, "DLSS.Feature.Create.Flags");
        g_quality[(*out)->id] = GetUI(p, "PerfQualityValue");
        g_createOutW[(*out)->id] = GetUI(p, "OutWidth");
        g_createOutH[(*out)->id] = GetUI(p, "OutHeight");
        LOGI("fovdlss: NGX feature %u created (handle %u, %ux%u -> %ux%u, flags %X)", feature, (*out)->id,
             GetUI(p, "Width"), GetUI(p, "Height"), GetUI(p, "OutWidth"), GetUI(p, "OutHeight"), GetUI(p, "DLSS.Feature.Create.Flags"));
    }
    return r;
}

// Names of the input base-offset parameters moved by the crop (render-resolution inputs).
static const char* kInBase[][2] = {
    {"DLSS.Input.Color.Subrect.Base.X", "DLSS.Input.Color.Subrect.Base.Y"},
    {"DLSS.Input.Depth.Subrect.Base.X", "DLSS.Input.Depth.Subrect.Base.Y"},
    {"DLSS.Input.Translucency.Subrect.Base.X", "DLSS.Input.Translucency.Subrect.Base.Y"},
    {"DLSS.Input.Bias.Current.Color.Subrect.Base.X", "DLSS.Input.Bias.Current.Color.Subrect.Base.Y"},
};

// Per DLSS handle: the private centre output (the game's feature reconstructs only the crop into it; test 152 showed
// that output sub-rectangles on the game's output are rejected: BAD00005). Dynamic resolution lets the game's feature
// take a smaller Width/Height + OutWidth/OutHeight than it was created with.
struct View { ID3D12Resource* out = nullptr; UINT w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
              NgxHandle* priv = nullptr; unsigned pcw = 0, pch = 0; bool failed = false;
              ID3D12Resource* pout = nullptr; NgxHandle* ph = nullptr; unsigned pw = 0, phh = 0; bool pfailed = false; unsigned ppreset = 0;
              unsigned cpreset = 0;
              ID3D12Resource* hist[2] = {}; unsigned hw = 0, hh = 0, hcur = 0; uint64_t hframe = 0;
              ID3D12Resource* mvc = nullptr; unsigned mvw = 0, mvh = 0; int pbx = -1, pby = -1; };   // moving crop: own MV crop, previous base   // periphery TAA history (output size)   // periphery: preset E DLAA at render size   // priv: our own DLSS feature sized for the crop
typedef unsigned(__cdecl* PFN_Release)(NgxHandle*);
static PFN_Release p_Release;
static std::unordered_map<unsigned, View> g_views;

// Deferred release (user 2026-11-05: two bluescreens, both while changing the centre size in game). Our textures and NGX
// features are referenced by command lists the game has recorded but the GPU has not run yet (several frames queued,
// plus the replay); releasing them at once freed memory the GPU still used. They now wait 5 s (and 30 more evaluates).
struct Dead { ID3D12Resource* res; NgxHandle* ngx; DWORD t; uint64_t ev; };
static std::mutex g_deadMu; static std::vector<Dead> g_dead; static std::atomic<uint64_t> g_evCount{0};
static void DeferRes(ID3D12Resource* r) { if (!r) return; std::lock_guard<std::mutex> l(g_deadMu); g_dead.push_back({r, nullptr, GetTickCount(), g_evCount.load()}); }
static void DeferNgx(NgxHandle* h) { if (!h) return; std::lock_guard<std::mutex> l(g_deadMu); g_dead.push_back({nullptr, h, GetTickCount(), g_evCount.load()}); }
static void FlushDead() {
    const uint64_t ev = ++g_evCount; const DWORD now = GetTickCount();
    std::vector<Dead> go;
    { std::lock_guard<std::mutex> l(g_deadMu);
      for (size_t i = 0; i < g_dead.size();) { if (now - g_dead[i].t >= 5000 && ev - g_dead[i].ev >= 30) { go.push_back(g_dead[i]); g_dead[i] = g_dead.back(); g_dead.pop_back(); } else i++; } }
    for (auto& d : go) { if (d.res) d.res->Release(); if (d.ngx && p_Release) p_Release(d.ngx); }
}

static ID3D12Resource* PrivateOut(ID3D12GraphicsCommandList* cl, unsigned id, ID3D12Resource* gameOut, UINT w, UINT h) {
    D3D12_RESOURCE_DESC gd = gameOut->GetDesc();
    View& v = g_views[id];
    if (v.out && v.w == w && v.h == h && v.fmt == gd.Format) return v.out;
    DeferRes(v.out);   // the GPU may still use it (queued frames)
    v.out = nullptr; v.w = v.h = 0;
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return nullptr;
    D3D12_RESOURCE_DESC d = gd; d.Width = w; d.Height = h; d.MipLevels = 1; d.DepthOrArraySize = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; d.Alignment = 0;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&v.out);
    dev->Release();
    if (FAILED(hr)) { LOGE("fovdlss: centre output %ux%u fmt %d failed %08lX", w, h, (int)gd.Format, hr); v.out = nullptr; return nullptr; }
    v.w = w; v.h = h; v.fmt = gd.Format;
    LOGI("fovdlss: handle %u centre output %ux%u fmt %d", id, w, h, (int)gd.Format);
    return v.out;
}
static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; x.Transition.StateBefore = a; x.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &x);
}


// ---- composite (+ cheap periphery TAA): output = centre DLSS crop inside, temporally accumulated input colour outside.
// Test 157: a second DLSS feature for the periphery costs as much as the crop saves with DLSS 310.6 (presets E / F / K / M
// all equal), so the periphery is stabilised by our own TAA (history per eye at output size, motion-vector reprojection,
// 3x3 neighbourhood clamp) - one compute pass.
static const char* kCompHlsl = R"(
Texture2D<float4> col  : register(t0);   // periphery source: game's input colour (render size) or a periphery DLSS result
Texture2D<float4> cen  : register(t1);   // centre DLSS output (crop size)
Texture2D<float2> mv   : register(t2);   // game's motion vectors (render size, low-res)
Texture2D<float4> hist : register(t3);   // previous output of this eye (output size)
RWTexture2D<float4> outp  : register(u0);   // game's DLSS output
RWTexture2D<float4> hnext : register(u1);   // next history
SamplerState lin : register(s0);
cbuffer C : register(b0) {
    uint ox, oy, cw, ch, ow, oh, feather, flags;   // flags: 1 debug border, 2 TAA on, 4 history valid
    float4 inRect;                                 // colour subrect: uv scale.xy, offset.zw
    float2 renderSize; float2 mvScale;             // MV * mvScale = render pixels
    float4 mvRect;                                 // MV subrect: uv scale.xy, offset.zw
    float blend; float3 pad;
};
float3 Tm(float3 c) { return c / (1.0 + max(c.r, max(c.g, c.b))); }   // tonemap-weighted blending (HDR fireflies)
float3 Itm(float3 c) { return c / max(1e-4, 1.0 - max(c.r, max(c.g, c.b))); }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ow || id.y >= oh) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(ow, oh);
    float2 cuv = uv * inRect.xy + inRect.zw;
    float4 c = col.SampleLevel(lin, cuv, 0);
    if (flags & 2) {
        float2 texel = inRect.xy / renderSize;
        float3 mn = Tm(c.rgb), mx = mn;
        [unroll] for (int y = -1; y <= 1; y++) [unroll] for (int x = -1; x <= 1; x++) {
            float3 n = Tm(col.SampleLevel(lin, cuv + float2(x, y) * texel, 0).rgb); mn = min(mn, n); mx = max(mx, n); }
        float2 m = mv.SampleLevel(lin, uv * mvRect.xy + mvRect.zw, 0) * mvScale / renderSize;   // uv offset to the previous frame
        float2 puv = uv + m;
        if ((flags & 4) && all(puv >= 0) && all(puv <= 1)) {
            float3 h = clamp(Tm(hist.SampleLevel(lin, puv, 0).rgb), mn, mx);
            c.rgb = Itm(lerp(h, Tm(c.rgb), blend));
        }
    }
    int2 q = int2(id.xy) - int2(ox, oy);
    if (q.x >= 0 && q.y >= 0 && q.x < (int)cw && q.y < (int)ch) {
        float4 d = cen[q];
        float e = min(min(q.x, q.y), min((int)cw - 1 - q.x, (int)ch - 1 - q.y));
        float w = feather > 0 ? saturate(e / (float)feather) : 1.0;
        c = lerp(c, d, w);
        if ((flags & 1) && e < max(4.0, cw / 150.0)) c = float4(4, 0, 0, 1);   // thick + bright (HDR): visible in the headset
    }
    outp[id.xy] = c;
    hnext[id.xy] = c;
}
)";
// Moving centre (eye tracking): the centre feature's history lives in crop coordinates, so when the crop moves by B1-B0
// the motion vectors of the crop get +(B1-B0): mv_crop = mv + (B1 - B0) (DLSS: previous position = current + mv).
static const char* kMvHlsl = R"(
Texture2D<float2> mvsrc : register(t0);
RWTexture2D<float2> mvout : register(u0);
cbuffer C : register(b0) { uint bx, by, w, h; float dx, dy; uint p0, p1; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= w || id.y >= h) return;
    mvout[id.xy] = mvsrc[id.xy + uint2(bx, by)] + float2(dx, dy);
}
)";
static ID3D12PipelineState* g_psoMv;
// Alternate-eye modes, an upscaler history per eye: that history is 2 frames old (the other eye was drawn in between),
// but the game's motion vectors point into the LAST frame's camera - the other eye's. This pass writes a copy of the
// motion vectors with the camera part moved to this eye's own previous camera; the upscaler reads the copy, the
// game keeps its real previous camera for everything else (after GOTGVR 0.7.44, Upscalers_and_TAA_Fixes 2.3).
//   mv_new = mv + (uv in this eye's previous frame - uv in the game's previous frame) x size / mv scale
static const char* kMvEyeHlsl = R"(
#pragma pack_matrix(row_major)
Texture2D<float4> mvsrc : register(t0);
Texture2D<float> dep : register(t1);
RWTexture2D<float2> mvout : register(u0);
cbuffer C : register(b0) { float4x4 ToGame; float4x4 ToEye; float4 Sz; float4 Dz; };   // Sz: mv w, h, mv scale x, y; Dz: depth w, h, depth base x, y
float2 Uv(float4 c) { return c.xy / c.w * float2(0.5, -0.5) + 0.5; }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)Sz.x || id.y >= (uint)Sz.y) return;
    float2 mv = mvsrc[id.xy].xy;
    float2 uv = (float2(id.xy) + 0.5) / Sz.xy;
    float d = dep[min(uint2(uv * Dz.xy), uint2(Dz.xy) - 1) + uint2(Dz.zw)];
    float4 c = float4(uv * float2(2, -2) + float2(-1, 1), d, 1.0);
    float4 a = mul(ToGame, c), b = mul(ToEye, c);
    if (a.w <= 1e-7 || b.w <= 1e-7 || abs(Sz.z) < 1e-9 || abs(Sz.w) < 1e-9) { mvout[id.xy] = mv; return; }
    mvout[id.xy] = mv + (Uv(b) - Uv(a)) * Sz.xy / Sz.zw;
}
)";
static ID3D12PipelineState* g_psoMvEye;
struct MvEye { bool on = false; float toGame[16], toEye[16]; };
static thread_local MvEye t_mvEye;
static std::atomic<uint64_t> s_mvEye{0}, s_mvEyeSkip{0};
typedef HRESULT(WINAPI* PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
static ID3D12RootSignature* g_rs; static ID3D12PipelineState* g_pso; static ID3D12DescriptorHeap* g_heap;
static UINT g_inc = 0, g_ring = 0; static const UINT kSets = 64, kPerSet = 6;
static bool g_compFailed = false;
static bool InitComposite(ID3D12Device* dev) {
    if (g_pso) return true;
    if (g_compFailed) return false;
    g_compFailed = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) { LOGE("fovdlss: d3dcompiler_47 missing"); return false; }
    ID3DBlob *cs = nullptr, *err = nullptr;
    if (FAILED(compile(kCompHlsl, strlen(kCompHlsl), "fovdlss", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &cs, &err))) {
        LOGE("fovdlss: composite shader: %s", err ? (const char*)err->GetBufferPointer() : "?"); if (err) err->Release(); return false; }
    D3D12_DESCRIPTOR_RANGE r[2] = {};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 4; r[0].BaseShaderRegister = 0; r[0].OffsetInDescriptorsFromTableStart = 0;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 2; r[1].BaseShaderRegister = 0; r[1].OffsetInDescriptorsFromTableStart = 4;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = r;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[1].Constants.Num32BitValues = 48; rp[1].Constants.ShaderRegister = 0;
    D3D12_STATIC_SAMPLER_DESC ss{}; ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; ss.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC rd{}; rd.NumParameters = 2; rd.pParameters = rp; rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
    ID3DBlob* sig = nullptr;
    if (FAILED(SerializeRS(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { LOGE("fovdlss: root signature"); cs->Release(); return false; }
    dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&g_rs);
    sig->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_rs; pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_pso);
    cs->Release();
    if (SUCCEEDED(compile(kMvHlsl, strlen(kMvHlsl), "fovdlss_mv", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &cs, &err))) {
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_psoMv);
        cs->Release();
    } else { LOGE("fovdlss: MV shader: %s", err ? (const char*)err->GetBufferPointer() : "?"); if (err) err->Release(); }
    if (SUCCEEDED(compile(kMvEyeHlsl, strlen(kMvEyeHlsl), "fovdlss_mveye", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &cs, &err))) {
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_psoMvEye);
        cs->Release();
    } else { LOGE("fovdlss: per-eye MV shader: %s", err ? (const char*)err->GetBufferPointer() : "?"); if (err) err->Release(); }
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kSets * kPerSet; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&g_heap);
    g_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!g_rs || !g_pso || !g_heap) { LOGE("fovdlss: composite pipeline failed"); return false; }
    g_compFailed = false;
    LOGI("fovdlss: composite pipeline ready (periphery TAA)");
    return true;
}
static DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    default: return f;
    }
}
struct CompositeArgs {
    ID3D12Resource* color; const float* inRect; ID3D12Resource* centre; ID3D12Resource* out;
    ID3D12Resource* mv; float mvRect[4]; float renderW, renderH, mvScaleX, mvScaleY;
    ID3D12Resource* histPrev; ID3D12Resource* histNext; bool histValid; bool taa; float blend;
    unsigned ox, oy, cw, ch, ow, oh, feather; bool debug;
};
// Records the composite on the game's command list right after the centre NGX evaluate (NGX itself changes the
// descriptor heaps / pipeline there, so the caller already re-binds its state afterwards). Inputs (colour, MV) are in
// NON_PIXEL_SHADER_RESOURCE around the NGX evaluate; centre / history textures are ours (kept in UAV between uses).
static bool Composite(ID3D12GraphicsCommandList* cl, const CompositeArgs& a) {
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return false;
    bool ok = InitComposite(dev);
    if (ok) {
        UINT set = (g_ring++ % kSets) * kPerSet;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += (SIZE_T)set * g_inc;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += (UINT64)set * g_inc;
        auto srv = [&](ID3D12Resource* r, DXGI_FORMAT fallback) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1;
            if (r) { d.Format = Typed(r->GetDesc().Format); dev->CreateShaderResourceView(r, &d, cpu); }
            else { d.Format = fallback; dev->CreateShaderResourceView(nullptr, &d, cpu); }   // null descriptor
            cpu.ptr += g_inc;
        };
        auto uav = [&](ID3D12Resource* r) {   // null resource -> null descriptor (writes are discarded)
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = r ? Typed(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            dev->CreateUnorderedAccessView(r, nullptr, &u, cpu); cpu.ptr += g_inc;
        };
        srv(a.color, DXGI_FORMAT_R16G16B16A16_FLOAT); srv(a.centre, DXGI_FORMAT_R16G16B16A16_FLOAT);
        srv(a.mv, DXGI_FORMAT_R16G16_FLOAT); srv(a.histPrev, DXGI_FORMAT_R16G16B16A16_FLOAT);
        uav(a.out); uav(a.histNext);
        const D3D12_RESOURCE_STATES srvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        Barrier(cl, a.centre, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srvState);
        if (a.histPrev) Barrier(cl, a.histPrev, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srvState);
        ID3D12DescriptorHeap* heaps[] = {g_heap};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(g_rs);
        cl->SetPipelineState(g_pso);
        cl->SetComputeRootDescriptorTable(0, gpu);
        uint32_t k[24] = {a.ox, a.oy, a.cw, a.ch, a.ow, a.oh, a.feather,
                          (a.debug ? 1u : 0u) | (a.taa && a.mv && a.histPrev ? 2u : 0u) | (a.histValid ? 4u : 0u)};
        float f[16] = {a.inRect[0], a.inRect[1], a.inRect[2], a.inRect[3], a.renderW, a.renderH, a.mvScaleX, a.mvScaleY,
                       a.mvRect[0], a.mvRect[1], a.mvRect[2], a.mvRect[3], a.blend, 0, 0, 0};
        memcpy(&k[8], f, sizeof(f));
        cl->SetComputeRoot32BitConstants(1, 24, k, 0);
        cl->Dispatch((a.ow + 7) / 8, (a.oh + 7) / 8, 1);
        if (a.histPrev) Barrier(cl, a.histPrev, srvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Barrier(cl, a.centre, srvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_RESOURCE_BARRIER ub[2] = {}; ub[0].Type = ub[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; ub[0].UAV.pResource = a.out; ub[1].UAV.pResource = a.histNext;
        cl->ResourceBarrier(a.histNext ? 2 : 1, ub);
    }
    dev->Release();
    return ok;
}

// Writes the crop of the game's MVs + offset into our own crop-size MV texture (left in NON_PIXEL_SHADER_RESOURCE).
static bool MvShift(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, ID3D12Resource* dst, unsigned bx, unsigned by,
                    unsigned w, unsigned h, float dx, float dy) {
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return false;
    bool ok = InitComposite(dev) && g_psoMv;
    if (ok) {
        UINT set = (g_ring++ % kSets) * kPerSet;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += (SIZE_T)set * g_inc;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += (UINT64)set * g_inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{}; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1; sd.Format = Typed(src->GetDesc().Format);
        dev->CreateShaderResourceView(src, &sd, cpu); cpu.ptr += g_inc;
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        for (int i = 0; i < 3; i++) { dev->CreateShaderResourceView(nullptr, &sd, cpu); cpu.ptr += g_inc; }
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{}; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; u.Format = Typed(dst->GetDesc().Format);
        dev->CreateUnorderedAccessView(dst, nullptr, &u, cpu); cpu.ptr += g_inc;
        u.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; dev->CreateUnorderedAccessView(nullptr, nullptr, &u, cpu);
        ID3D12DescriptorHeap* heaps[] = {g_heap};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(g_rs);
        cl->SetPipelineState(g_psoMv);
        cl->SetComputeRootDescriptorTable(0, gpu);
        uint32_t k[24] = {bx, by, w, h}; memcpy(&k[4], &dx, 4); memcpy(&k[5], &dy, 4);
        cl->SetComputeRoot32BitConstants(1, 24, k, 0);
        cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        Barrier(cl, dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    dev->Release();
    return ok;
}

// ---- CAMMV: the right eye's motion vectors from depth and the right eye's own previous camera (AKN DLSS D1m "CAMMV",
// VR_ESSENTIALS §9). The right eye's evaluate is RECORDED on the shadow list while the game records its frame, but the
// right eye's camera of that frame is only known at Present (right-eye set-up): the dispatch reads its matrix from an
// upload-heap slot that CamMvFrame() fills at Present, before the shadow lists run.
// Why: the right eye is the left eye's frame replayed with a moved camera, so the game's motion vectors (made for the left
// eye) give the right eye's DLSS a false eye-offset motion = smear in the right eye. Modes (config RightEyeMotionFix):
// 0 off (the game's vectors), 1 measure only, 2 camera motion only (no smear, but wind / character motion is lost),
// 4 (default) the right eye's own camera motion + the LEFT eye's object motion at the same world point.
int g_camMv = 4; int g_camMvJitter = 1;
static const char* kCamHlsl = R"(
Texture2D<float> depth : register(t0);
Texture2D<float2> gmv : register(t1);
Texture2D<float4> ltex : register(t2);   // LEFTOBJ (mode 4): the left eye's game motion vectors (xy) + depth (z), copied at its evaluate
RWTexture2D<float2> outmv : register(u0);
RWByteAddressBuffer st : register(u1);
cbuffer C : register(b0) { row_major float4x4 M; float W, H, sx, sy; float jx, jy; uint mode, slot; uint valid, valid2, lvalid, p3; row_major float4x4 M2; row_major float4x4 M3; };
float2 CamMv(float4x4 m, float2 ndc, float d, float2 fallback) {
    float4 p = mul(m, float4(ndc, d, 1));
    if (p.w <= 1e-6) return fallback;
    float2 pn = p.xy / p.w;
    return (float2((pn.x - ndc.x) * 0.5 * W, -(pn.y - ndc.y) * 0.5 * H) - float2(jx, jy)) / float2(sx, sy);
}
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (mode == 99) { if (id.x == 0 && id.y == 0) st.Store4(slot * 32, uint4(0, 0, 0, 0)); if (id.x == 1 && id.y == 0) st.Store4(slot * 32 + 16, uint4(0, 0, 0, 0)); return; }
    if (id.x >= (uint)W || id.y >= (uint)H) return;
    float2 g = gmv[id.xy];
    if (valid == 0) { if (mode >= 2) outmv[id.xy] = g; return; }
    float d = depth[id.xy];
    float2 ndc = float2((id.x + 0.5) / W * 2 - 1, 1 - (id.y + 0.5) / H * 2);
    float2 mv = CamMv(M, ndc, d, g);
    // LEFTOBJ (mode 4): the right eye's own camera motion + the LEFT eye's object motion (wind, characters) at the same
    // world point. The left eye is the game's own pass: its vectors are right for everything. M2 = right clip -> left clip,
    // M3 = left clip -> left previous clip (its camera motion). Not seen by the left eye (depths disagree) = camera only.
    float objn = 0; bool matched = false;
    if (mode == 4) {
        float2 o = mv;
        float4 pl = mul(M2, float4(ndc, d, 1));
        if (lvalid != 0 && valid2 != 0 && pl.w > 1e-6) {
            float2 nl = pl.xy / pl.w; float dlp = pl.z / pl.w;
            int2 q = int2(floor((nl.x * 0.5 + 0.5) * W), floor((0.5 - nl.y * 0.5) * H));
            if (q.x >= 0 && q.y >= 0 && q.x < (int)W && q.y < (int)H) {
                float4 L = ltex[q];
                float tol = 0.02 * min(max(abs(L.z), abs(dlp)), max(1 - L.z, 1 - dlp)) + 1e-6;
                if (abs(L.z - dlp) <= tol) {
                    float2 nq = float2((q.x + 0.5) / W * 2 - 1, 1 - (q.y + 0.5) / H * 2);
                    float2 obj = L.xy - CamMv(M3, nq, L.z, L.xy);
                    o = mv + obj; matched = true; objn = abs(obj.x * sx) + abs(obj.y * sy);
                }
            }
        }
        outmv[id.xy] = o;
    }
    else if (mode >= 2) outmv[id.xy] = mv;
    if ((id.x & 7) == 0 && (id.y & 7) == 0) {
        float2 dd = (mv - g) * float2(sx, sy);   // pixels
        st.InterlockedAdd(slot * 32 + 0, (uint)(min(abs(dd.x) + abs(dd.y), 4000.0) * 16));
        st.InterlockedAdd(slot * 32 + 4, asuint(int(clamp(dd.x, -4000, 4000) * 16)));
        st.InterlockedAdd(slot * 32 + 8, asuint(int(clamp(dd.y, -4000, 4000) * 16)));
        st.InterlockedAdd(slot * 32 + 12, 1);
        float2 gp = g * float2(sx, sy);
        st.InterlockedAdd(slot * 32 + 16, (uint)(min(abs(gp.x) + abs(gp.y), 4000.0) * 16));
        float2 cp = mv * float2(sx, sy);
        st.InterlockedAdd(slot * 32 + 20, (uint)(min(abs(cp.x) + abs(cp.y), 4000.0) * 16));
        if (mode == 4 && matched) {   // matched share + mean object motion taken from the left eye
            st.InterlockedAdd(slot * 32 + 24, (uint)(min(objn, 4000.0) * 16)); st.InterlockedAdd(slot * 32 + 28, 1);
        }
    }
}
)";
// LEFTOBJ: the left eye's motion vectors + depth, copied at the left eye's evaluate (the right eye's replay reuses those
// textures before its own evaluate runs) into one float4 texture the right eye's pass reads.
static const char* kLeftHlsl = R"(
Texture2D<float> depth : register(t0);
Texture2D<float2> gmv : register(t1);
RWTexture2D<float4> o : register(u0);
cbuffer C : register(b0) { uint W, H; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) return;
    o[id.xy] = float4(gmv[id.xy], depth[id.xy], 1);
}
)";
static ID3D12RootSignature* g_leftRs; static ID3D12PipelineState* g_leftPso; static bool g_leftFailed = false;
static ID3D12Resource* g_leftTex = nullptr; static UINT g_leftW = 0, g_leftH = 0; static std::atomic<uint64_t> s_leftCopies{0};
static ID3D12RootSignature* g_camRs; static ID3D12PipelineState* g_camPso; static bool g_camFailed = false;
static ID3D12Resource* g_camCb; static uint8_t* g_camCbPtr; static ID3D12Resource* g_camStats; static ID3D12Resource* g_camRb; static uint8_t* g_camRbPtr;
static const UINT kCamSlots = 16;
static std::mutex g_camMu; static std::vector<UINT> g_camPending; static UINT g_camNext = 0;
struct CamOut { ID3D12Resource* tex = nullptr; UINT w = 0, h = 0; };
static CamOut g_camOut[4]; static UINT g_camOutNext = 0;
static std::atomic<uint64_t> s_camDispatch{0}, s_camSubst{0}, s_camNoM{0};
static float g_camPrevJit[2] = {0, 0}; static bool g_camPrevJitOk = false;
static bool InitCamMv(ID3D12Device* dev) {
    if (g_camPso) return true;
    if (g_camFailed) return false;
    g_camFailed = true;
    if (!InitComposite(dev)) return false;   // descriptor heap ring
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    ID3DBlob *cs = nullptr, *err = nullptr;
    if (!compile || FAILED(compile(kCamHlsl, strlen(kCamHlsl), "cammv", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &cs, &err))) {
        LOGE("cammv: shader: %s", err ? (const char*)err->GetBufferPointer() : "?"); if (err) err->Release(); return false; }
    D3D12_DESCRIPTOR_RANGE r[2] = {};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 4; r[0].BaseShaderRegister = 0; r[0].OffsetInDescriptorsFromTableStart = 0;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 2; r[1].BaseShaderRegister = 0; r[1].OffsetInDescriptorsFromTableStart = 4;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = r;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[1].Descriptor.ShaderRegister = 0;
    D3D12_ROOT_SIGNATURE_DESC rd{}; rd.NumParameters = 2; rd.pParameters = rp;
    ID3DBlob* sig = nullptr;
    if (FAILED(SerializeRS(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { LOGE("cammv: root signature"); cs->Release(); return false; }
    dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&g_camRs); sig->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_camRs; pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_camPso); cs->Release();
    auto buffer = [&](D3D12_HEAP_TYPE t, UINT64 size, D3D12_RESOURCE_FLAGS f, D3D12_RESOURCE_STATES s, ID3D12Resource** out) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = t;
        D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = f;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, s, nullptr, __uuidof(ID3D12Resource), (void**)out));
    };
    bool ok = g_camRs && g_camPso;
    ok = ok && buffer(D3D12_HEAP_TYPE_UPLOAD, kCamSlots * 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &g_camCb);
    ok = ok && buffer(D3D12_HEAP_TYPE_DEFAULT, kCamSlots * 32, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &g_camStats);
    ok = ok && buffer(D3D12_HEAP_TYPE_READBACK, kCamSlots * 32, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &g_camRb);
    D3D12_RANGE none{0, 0};
    ok = ok && SUCCEEDED(g_camCb->Map(0, &none, (void**)&g_camCbPtr)) && SUCCEEDED(g_camRb->Map(0, nullptr, (void**)&g_camRbPtr));
    if (!ok) { LOGE("cammv: resources failed"); return false; }
    memset(g_camCbPtr, 0, kCamSlots * 256);
    g_camFailed = false;
    LOGI("cammv: pipeline ready");
    return true;
}
// Shadow list, right eye: records our camera motion pass. Returns our MV texture (mode 2 / 4) or nullptr (keep the game's).
static ID3D12Resource* CamMvRecord(ID3D12GraphicsCommandList* cl, ID3D12Resource* depthR, ID3D12Resource* mvR, unsigned w, unsigned h, float sx, float sy, float jitX, float jitY) {
    if (!g_camMv || !depthR || !mvR || !w || !h) return nullptr;
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return nullptr;
    ID3D12Resource* out = nullptr; bool ok = InitCamMv(dev);
    if (ok) {
        UINT slot;
        { std::lock_guard<std::mutex> l(g_camMu); slot = g_camNext++ % kCamSlots; g_camPending.push_back(slot); }
        // jitter: per-slot constants written now (known at record time); the matrix comes at Present
        float* f = (float*)(g_camCbPtr + slot * 256);
        f[16] = (float)w; f[17] = (float)h; f[18] = sx; f[19] = sy;
        float dj[2] = {0, 0};
        if (g_camPrevJitOk && g_camMvJitter) { dj[0] = g_camMvJitter * (g_camPrevJit[0] - jitX); dj[1] = g_camMvJitter * (g_camPrevJit[1] - jitY); }
        g_camPrevJit[0] = jitX; g_camPrevJit[1] = jitY; g_camPrevJitOk = true;
        f[20] = dj[0]; f[21] = dj[1];
        uint32_t* u = (uint32_t*)f; u[22] = (uint32_t)g_camMv; u[23] = slot; u[24] = 0;   // valid = 0 until CamMvFrame
        if (g_camMv >= 2) {
            CamOut& o = g_camOut[g_camOutNext++ % 4];
            if (!o.tex || o.w != w || o.h != h) {
                if (o.tex) DeferRes(o.tex); o.tex = nullptr;
                D3D12_RESOURCE_DESC d = mvR->GetDesc(); d.Width = w; d.Height = h; d.MipLevels = 1; d.DepthOrArraySize = 1; d.Alignment = 0;
                d.Format = DXGI_FORMAT_R16G16_FLOAT; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&o.tex);
                o.w = w; o.h = h;
                if (o.tex) LOGI("cammv: own motion-vector texture %ux%u", w, h);
            }
            out = o.tex;
            if (!out) u[22] = 1;
        }
        UINT set = (g_ring++ % kSets) * kPerSet;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += (SIZE_T)set * g_inc;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += (UINT64)set * g_inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{}; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
        DXGI_FORMAT df = depthR->GetDesc().Format;
        sd.Format = (df == DXGI_FORMAT_R32_TYPELESS || df == DXGI_FORMAT_D32_FLOAT) ? DXGI_FORMAT_R32_FLOAT : df == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : df == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : df;
        dev->CreateShaderResourceView(depthR, &sd, cpu); cpu.ptr += g_inc;
        sd.Format = Typed(mvR->GetDesc().Format); dev->CreateShaderResourceView(mvR, &sd, cpu); cpu.ptr += g_inc;
        {   // t2: the left eye's copy (LEFTOBJ, mode 4) when it exists at this size, else a null view
            const bool lok = g_camMv == 4 && g_leftTex && g_leftW == w && g_leftH == h;
            u[26] = lok ? 1u : 0u;
            sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; dev->CreateShaderResourceView(lok ? g_leftTex : nullptr, &sd, cpu); cpu.ptr += g_inc;
        }
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        dev->CreateShaderResourceView(nullptr, &sd, cpu); cpu.ptr += g_inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; ud.Format = DXGI_FORMAT_R16G16_FLOAT;
        dev->CreateUnorderedAccessView(out, nullptr, &ud, cpu); cpu.ptr += g_inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC bu{}; bu.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; bu.Format = DXGI_FORMAT_R32_TYPELESS;
        bu.Buffer.NumElements = kCamSlots * 8; bu.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        dev->CreateUnorderedAccessView(g_camStats, nullptr, &bu, cpu);
        ID3D12DescriptorHeap* heaps[] = {g_heap};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(g_camRs);
        cl->SetPipelineState(g_camPso);
        cl->SetComputeRootDescriptorTable(0, gpu);
        // clear this slot's statistics (a second tiny constant slot: same matrix area, mode 99)
        UINT cslot;
        { std::lock_guard<std::mutex> l(g_camMu); cslot = g_camNext++ % kCamSlots; }
        uint32_t* cu = (uint32_t*)(g_camCbPtr + cslot * 256); cu[22] = 99; cu[23] = slot;
        cl->SetComputeRootConstantBufferView(1, g_camCb->GetGPUVirtualAddress() + cslot * 256);
        cl->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER ub{}; ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; ub.UAV.pResource = g_camStats;
        cl->ResourceBarrier(1, &ub);
        cl->SetComputeRootConstantBufferView(1, g_camCb->GetGPUVirtualAddress() + slot * 256);
        cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        cl->ResourceBarrier(1, &ub);
        Barrier(cl, g_camStats, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyBufferRegion(g_camRb, slot * 32, g_camStats, slot * 32, 32);
        Barrier(cl, g_camStats, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (out) Barrier(cl, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        s_camDispatch++;
    }
    dev->Release();
    return out;
}
static bool InitLeftCopy(ID3D12Device* dev) {
    if (g_leftPso) return true;
    if (g_leftFailed) return false;
    g_leftFailed = true;
    if (!InitComposite(dev)) return false;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    ID3DBlob *cs = nullptr, *err = nullptr;
    if (!compile || FAILED(compile(kLeftHlsl, strlen(kLeftHlsl), "leftobj", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &cs, &err))) {
        LOGE("leftobj: shader: %s", err ? (const char*)err->GetBufferPointer() : "?"); if (err) err->Release(); return false; }
    D3D12_DESCRIPTOR_RANGE r[2] = {};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 2; r[0].BaseShaderRegister = 0; r[0].OffsetInDescriptorsFromTableStart = 0;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 1; r[1].BaseShaderRegister = 0; r[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = r;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[1].Constants.ShaderRegister = 0; rp[1].Constants.Num32BitValues = 2;
    D3D12_ROOT_SIGNATURE_DESC rd{}; rd.NumParameters = 2; rd.pParameters = rp;
    ID3DBlob* sig = nullptr;
    if (FAILED(SerializeRS(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { LOGE("leftobj: root signature"); cs->Release(); return false; }
    dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&g_leftRs); sig->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_leftRs; pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_leftPso); cs->Release();
    if (!g_leftRs || !g_leftPso) { LOGE("leftobj: pipeline failed"); return false; }
    g_leftFailed = false; LOGI("leftobj: pipeline ready");
    return true;
}
// Game list, left eye's evaluate: copy its motion vectors + depth (render subrect w x h) into g_leftTex.
static void LeftCopyRecord(ID3D12GraphicsCommandList* cl, ID3D12Resource* depthR, ID3D12Resource* mvR, unsigned w, unsigned h) {
    if (!depthR || !mvR || !w || !h) return;
    if (cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && cl->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return;
    if (InitLeftCopy(dev)) {
        if (!g_leftTex || g_leftW != w || g_leftH != h) {
            if (g_leftTex) DeferRes(g_leftTex);
            g_leftTex = nullptr;
            D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, __uuidof(ID3D12Resource), (void**)&g_leftTex);
            g_leftW = w; g_leftH = h;
            LOGI("leftobj: left-eye motion copy %ux%u %s", w, h, g_leftTex ? "made" : "FAILED");
        }
        if (g_leftTex) {
            UINT set = (g_ring++ % kSets) * kPerSet;
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += (SIZE_T)set * g_inc;
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += (UINT64)set * g_inc;
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{}; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
            DXGI_FORMAT df = depthR->GetDesc().Format;
            sd.Format = (df == DXGI_FORMAT_R32_TYPELESS || df == DXGI_FORMAT_D32_FLOAT) ? DXGI_FORMAT_R32_FLOAT : df == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : df == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : df;
            dev->CreateShaderResourceView(depthR, &sd, cpu); cpu.ptr += g_inc;
            sd.Format = Typed(mvR->GetDesc().Format); dev->CreateShaderResourceView(mvR, &sd, cpu); cpu.ptr += g_inc;
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; ud.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            dev->CreateUnorderedAccessView(g_leftTex, nullptr, &ud, cpu);
            Barrier(cl, g_leftTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ID3D12DescriptorHeap* heaps[] = {g_heap};
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetComputeRootSignature(g_leftRs);
            cl->SetPipelineState(g_leftPso);
            cl->SetComputeRootDescriptorTable(0, gpu);
            const UINT wh[2] = {w, h}; cl->SetComputeRoot32BitConstants(1, 2, wh, 0);
            cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
            Barrier(cl, g_leftTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            s_leftCopies++;
        }
    }
    dev->Release();
}
static void CamMvAfter(ID3D12GraphicsCommandList* cl, ID3D12Resource* out) {
    if (out) Barrier(cl, out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}
void CamMvFrame(const double* M, const double* M2, const double* M3) {
    std::vector<UINT> pend;
    { std::lock_guard<std::mutex> l(g_camMu); pend.swap(g_camPending); }
    if (!g_camCbPtr) return;
    if (!M) s_camNoM++;
    for (UINT s : pend) {
        float* f = (float*)(g_camCbPtr + s * 256);
        if (M) for (int i = 0; i < 16; ++i) f[i] = (float)M[i];
        if (M2) for (int i = 0; i < 16; ++i) f[28 + i] = (float)M2[i];
        if (M3) for (int i = 0; i < 16; ++i) f[44 + i] = (float)M3[i];
        ((uint32_t*)f)[24] = M ? 1u : 0u; ((uint32_t*)f)[25] = (M && M2 && (g_camMv != 4 || M3)) ? 1u : 0u;
    }
    // statistics of slots written a while ago (the GPU is long done with them)
    static DWORD t0 = 0; static double sAbs = 0, sDx = 0, sDy = 0, sG = 0, sC = 0, sR = 0; static uint64_t sN = 0, sM = 0;
    if (g_camRbPtr && !pend.empty()) {
        UINT old = (pend.front() + kCamSlots - 8) % kCamSlots;
        const uint32_t* q = (const uint32_t*)(g_camRbPtr + old * 32);
        if (q[3] > 0 && q[3] < 100000) { sAbs += q[0] / 16.0; sDx += (int32_t)q[1] / 16.0; sDy += (int32_t)q[2] / 16.0; sG += q[4] / 16.0; sC += q[5] / 16.0; sR += q[6] / 16.0; sN += q[3]; sM += q[7]; }
    }
    DWORD now = GetTickCount();
    if (now - t0 >= 5000) {
        t0 = now;
        if (g_camMv) LOGI("cammv %d: right eye, ours vs the game's motion vectors: mean |difference| %.2f px, mean difference x %+.2f y %+.2f px | mean |game| %.2f px, mean |ours| %.2f px (%llu samples) | passes %llu, handed to DLSS %llu, frames without matrix %llu, jitter mode %d",
                      g_camMv, sN ? sAbs / sN : 0.0, sN ? sDx / sN : 0.0, sN ? sDy / sN : 0.0, sN ? sG / sN : 0.0, sN ? sC / sN : 0.0, (unsigned long long)sN,
                      (unsigned long long)s_camDispatch.exchange(0), (unsigned long long)s_camSubst.exchange(0), (unsigned long long)s_camNoM.exchange(0), g_camMvJitter);
        if (g_camMv == 4) LOGI("leftobj: right eye takes the left eye's object motion on %.0f %% of the picture, mean %.2f px there | left copies %llu",
                                sN ? 100.0 * sM / sN : 0.0, sM ? sR / sM : 0.0, (unsigned long long)s_leftCopies.exchange(0));
        sAbs = sDx = sDy = sG = sC = sR = 0; sN = 0; sM = 0;
    }
}

static const char* kPresetKeys[] = {"DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.Quality", "DLSS.Hint.Render.Preset.Balanced",
    "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality"};
static ID3D12Resource* MakeTex(ID3D12GraphicsCommandList* cl, ID3D12Resource* like, UINT w, UINT h) {
    ID3D12Device* dev = nullptr; ID3D12Resource* t = nullptr;
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return nullptr;
    D3D12_RESOURCE_DESC d = like->GetDesc(); d.Width = w; d.Height = h; d.MipLevels = 1; d.DepthOrArraySize = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; d.Alignment = 0;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&t);
    dev->Release();
    return t;
}
// Periphery: the whole eye through a second, cheap DLSS feature (preset E) as DLAA at render size - temporally stable
// edges without the cost of the big model at output size. Returns the render-size result or nullptr (-> raw colour).
static ID3D12Resource* Periphery(PFN_Eval orig, ID3D12GraphicsCommandList* cl, const NgxHandle* h, NgxParam* p, void* cb,
                                 ID3D12Resource* gameOut, unsigned rw, unsigned rh, unsigned outW, unsigned outH, unsigned gameFlags) {
    View* v;
    { std::lock_guard<std::mutex> l(g_mu); v = &g_views[h->id]; }
    if (!v->pout || v->pw != rw || v->phh != rh) {
        DeferRes(v->pout); v->pout = nullptr;
        DeferNgx(v->ph); v->ph = nullptr;
        v->pout = MakeTex(cl, gameOut, rw, rh); v->pw = rw; v->phh = rh; v->pfailed = false;
        if (!v->pout) { LOGE("fovdlss: periphery texture %ux%u failed", rw, rh); return nullptr; }
    }
    if (v->ph && v->ppreset != g_cfg.periphPreset) { DeferNgx(v->ph); v->ph = nullptr; v->pfailed = false; }
    p->Set("Output", v->pout); p->Set("OutWidth", rw); p->Set("OutHeight", rh);
    if (!v->ph && !v->pfailed) {
        v->ppreset = g_cfg.periphPreset;
        unsigned oldQ = GetUI(p, "PerfQualityValue"), oldP[6];
        for (int i = 0; i < 6; i++) { oldP[i] = GetUI(p, kPresetKeys[i]); p->Set(kPresetKeys[i], g_cfg.periphPreset); }
        p->Set("PerfQualityValue", 5);   // NVSDK_NGX_PerfQuality_Value_DLAA
        p->Set("DLSS.Feature.Create.Flags", (int)gameFlags);
        unsigned cr = o_Create(cl, kSR, p, &v->ph);
        LOGI("fovdlss: periphery DLSS (preset %c, DLAA %ux%u) for handle %u: result %08X", (char)('A' - 1 + g_cfg.periphPreset), rw, rh, h->id, cr);
        if (!Ok(cr)) { v->ph = nullptr; v->pfailed = true; }
        p->Set("PerfQualityValue", (int)oldQ);
        for (int i = 0; i < 6; i++) p->Set(kPresetKeys[i], oldP[i]);
    }
    unsigned r = v->ph ? orig(cl, v->ph, p, cb) : 0xBAD00005u;
    p->Set("Output", gameOut); p->Set("OutWidth", outW); p->Set("OutHeight", outH);
    return Ok(r) ? v->pout : nullptr;
}

static unsigned Evaluate(PFN_Eval orig, ID3D12GraphicsCommandList* cl, const NgxHandle* h, NgxParam* p, void* cb) {
    FlushDead();
    s_eval++;
    Config cfg; float c[2] = {0.5f, 0.5f}; unsigned feature = 0, flags = 0; bool known = false;
    {
        std::lock_guard<std::mutex> l(g_mu);
        cfg = g_cfg;
        int e = t_eye; if (e >= 0 && e < 2) { c[0] = g_center[e][0]; c[1] = g_center[e][1]; }
        if (h) { auto it = g_feature.find(h->id); if (it != g_feature.end()) { known = true; feature = it->second; flags = g_flags[h->id]; } }
    }
    const bool sr = known && feature == kSR;
    if (sr && p) {   // scene (render) size for other foveation users (VRS)
        unsigned w = GetUI(p, "DLSS.Render.Subrect.Dimensions.Width"), hh = GetUI(p, "DLSS.Render.Subrect.Dimensions.Height");
        if (!w) w = GetUI(p, "Width");
        if (!hh) hh = GetUI(p, "Height");
        g_lastRW = w; g_lastRH = hh;
    }
    if (g_camMv == 4 && t_twoPass && sr && p && h && t_eye == 0 && !cfg.enabled) {   // (not with foveated DLSS: the right-eye pass below is off then)   // LEFTOBJ: keep the left eye's vectors + depth for the right eye's pass
        ID3D12Resource* dR = nullptr; ID3D12Resource* mR = nullptr;
        unsigned w = GetUI(p, "DLSS.Render.Subrect.Dimensions.Width"), hh = GetUI(p, "DLSS.Render.Subrect.Dimensions.Height");
        if (!w) w = GetUI(p, "Width");
        if (!hh) hh = GetUI(p, "Height");
        if (Ok(p->Get("Depth", &dR)) && Ok(p->Get("MotionVectors", &mR)) && dR && mR) LeftCopyRecord(cl, dR, mR, w, hh);
    }
    if (g_camMv && t_twoPass && sr && p && h && t_eye == 1) {   // CAMMV: right eye's camera motion (measure / replace the game's vectors)
        ID3D12Resource* dR = nullptr; ID3D12Resource* mR = nullptr;
        unsigned w = GetUI(p, "DLSS.Render.Subrect.Dimensions.Width"), hh = GetUI(p, "DLSS.Render.Subrect.Dimensions.Height");
        if (!w) w = GetUI(p, "Width");
        if (!hh) hh = GetUI(p, "Height");
        float sx = GetF(p, "MV.Scale.X"), sy = GetF(p, "MV.Scale.Y"); if (sx == 0) sx = 1; if (sy == 0) sy = 1;
        if (Ok(p->Get("Depth", &dR)) && Ok(p->Get("MotionVectors", &mR)) && dR && mR && !cfg.enabled) {
            ID3D12Resource* ours = CamMvRecord(cl, dR, mR, w, hh, sx, sy, GetF(p, "Jitter.Offset.X"), GetF(p, "Jitter.Offset.Y"));
            if (ours) {
                p->Set("MotionVectors", ours); s_camSubst++;
                unsigned r = orig(cl, h, p, cb);
                p->Set("MotionVectors", mR);
                CamMvAfter(cl, ours);
                return r;
            }
        }
    }
    if (!cfg.enabled || !sr || !p || !h) { if (cfg.enabled && !sr) s_skipped++; return orig(cl, h, p, cb); }
    unsigned outW = GetUI(p, "OutWidth"), outH = GetUI(p, "OutHeight");
    {
        unsigned cw0 = 0, ch0 = 0;
        {
            std::lock_guard<std::mutex> l(g_mu);
            auto iw = g_createOutW.find(h->id), ih = g_createOutH.find(h->id);
            if (iw != g_createOutW.end()) cw0 = iw->second;
            if (ih != g_createOutH.end()) ch0 = ih->second;
        }
        const unsigned evW = outW, evH = outH, inW0 = GetUI(p, "Width"), inH0 = GetUI(p, "Height");
        if (cw0 && ch0 && (outW <= inW0 || outH <= inH0 || !outW || !outH)) { outW = cw0; outH = ch0; }
        static std::atomic<int> s_sizeLogs{0};
        if (cfg.enabled && s_sizeLogs.fetch_add(1) < 2)
            LOGI("fovdlss: evaluate sizes: input %ux%u, evaluate OutWidth/Height %ux%u, created %ux%u -> using %ux%u", inW0, inH0,
                 evW, evH, cw0, ch0, outW, outH);
    }
    const unsigned inW = GetUI(p, "Width"), inH = GetUI(p, "Height");
    unsigned rw = GetUI(p, "DLSS.Render.Subrect.Dimensions.Width"), rh = GetUI(p, "DLSS.Render.Subrect.Dimensions.Height");
    const unsigned rwOrig = rw, rhOrig = rh;
    if (!rw) rw = inW;
    if (!rh) rh = inH;
    ID3D12Resource* gameOut = nullptr;
    if (!Ok(p->Get("Output", &gameOut)) || !gameOut || !outW || !outH || !rw || !rh) { s_skipped++; return orig(cl, h, p, cb); }
    const float sx = (float)outW / rw, sy = (float)outH / rh;
    unsigned cw = std::max(16u, (unsigned)(rw * std::clamp(cfg.width, 0.1f, 1.0f)) & ~1u);
    unsigned ch = std::max(16u, (unsigned)(rh * std::clamp(cfg.height, 0.1f, 1.0f)) & ~1u);
    int bx = (int)std::lround(c[0] * rw - cw * 0.5f), by = (int)std::lround(c[1] * rh - ch * 0.5f);
    bx = std::clamp(bx, 0, (int)(rw - cw)); by = std::clamp(by, 0, (int)(rh - ch));
    const unsigned ow = (unsigned)std::lround(cw * sx), oh = (unsigned)std::lround(ch * sy);
    const unsigned obx = (unsigned)std::lround(bx * sx), oby = (unsigned)std::lround(by * sy);
    ID3D12Resource* periph = cfg.periphDlss && rw == inW && rh == inH ? Periphery(orig, cl, h, p, cb, gameOut, rw, rh, outW, outH, flags) : nullptr;
    ID3D12Resource* priv = nullptr;
    { std::lock_guard<std::mutex> l(g_mu); priv = PrivateOut(cl, h->id, gameOut, ow, oh); }
    if (!priv) { s_skipped++; return orig(cl, h, p, cb); }
    unsigned saved[5][2] = {};
    ID3D12Resource* gameMv = nullptr; ID3D12Resource* mvCrop = nullptr;
    auto restore = [&] {   // the caller reuses the parameter block
        for (int i = 0; i < 4; i++) { p->Set(kInBase[i][0], saved[i][0]); p->Set(kInBase[i][1], saved[i][1]); }
        p->Set("DLSS.Input.MV.Subrect.Base.X", saved[4][0]); p->Set("DLSS.Input.MV.Subrect.Base.Y", saved[4][1]);
        p->Set("Output", gameOut);
        if (gameMv) p->Set("MotionVectors", gameMv);
        p->Set("Width", inW); p->Set("Height", inH); p->Set("OutWidth", outW); p->Set("OutHeight", outH);
        p->Set("DLSS.Render.Subrect.Dimensions.Width", rwOrig ? rwOrig : rw); p->Set("DLSS.Render.Subrect.Dimensions.Height", rhOrig ? rhOrig : rh);
    };
    for (int i = 0; i < 4; i++) {
        saved[i][0] = GetUI(p, kInBase[i][0]); saved[i][1] = GetUI(p, kInBase[i][1]);
        p->Set(kInBase[i][0], saved[i][0] + (unsigned)bx); p->Set(kInBase[i][1], saved[i][1] + (unsigned)by);
    }
    const bool mvLow = (flags & kMVLowRes) != 0;
    saved[4][0] = GetUI(p, "DLSS.Input.MV.Subrect.Base.X"); saved[4][1] = GetUI(p, "DLSS.Input.MV.Subrect.Base.Y");
    p->Set("DLSS.Input.MV.Subrect.Base.X", saved[4][0] + (mvLow ? (unsigned)bx : obx));
    p->Set("DLSS.Input.MV.Subrect.Base.Y", saved[4][1] + (mvLow ? (unsigned)by : oby));
    // moved crop (eye tracking): shifted MVs into our own crop texture
    {
        int pbx, pby;
        { std::lock_guard<std::mutex> l(g_mu); View& v = g_views[h->id]; pbx = v.pbx; pby = v.pby; v.pbx = bx; v.pby = by; }
        if (pbx >= 0 && (pbx != bx || pby != by) && Ok(p->Get("MotionVectors", &gameMv)) && gameMv) {
            const unsigned mw = mvLow ? cw : ow, mh = mvLow ? ch : oh;
            float scx = 1, scy = 1; p->Get("MV.Scale.X", &scx); p->Get("MV.Scale.Y", &scy);
            float dpx = (float)(bx - pbx) * (mvLow ? 1.0f : sx), dpy = (float)(by - pby) * (mvLow ? 1.0f : sy);
            {
                std::lock_guard<std::mutex> l(g_mu); View& v = g_views[h->id];
                if (!v.mvc || v.mvw != mw || v.mvh != mh) { DeferRes(v.mvc); v.mvc = MakeTex(cl, gameMv, mw, mh); v.mvw = mw; v.mvh = mh; }
                mvCrop = v.mvc;
            }
            if (mvCrop && MvShift(cl, gameMv, mvCrop, saved[4][0] + (mvLow ? bx : obx), saved[4][1] + (mvLow ? by : oby), mw, mh,
                                  scx != 0 ? dpx / scx : dpx, scy != 0 ? dpy / scy : dpy)) {
                p->Set("MotionVectors", mvCrop);
                p->Set("DLSS.Input.MV.Subrect.Base.X", 0u); p->Set("DLSS.Input.MV.Subrect.Base.Y", 0u);
                s_moved++;
            } else mvCrop = nullptr;
        }
    }
    p->Set("Output", priv);
    p->Set("Width", cw); p->Set("Height", ch);
    p->Set("OutWidth", ow); p->Set("OutHeight", oh);
    p->Set("DLSS.Render.Subrect.Dimensions.Width", cw); p->Set("DLSS.Render.Subrect.Dimensions.Height", ch);
    // The game's feature rejects a smaller output (BAD00005, test 153): reconstruct the crop with our own feature,
    // created from the game's parameter block (its quality / flags / preset settings) at the crop's sizes.
    NgxHandle* ph = nullptr;
    {
        std::lock_guard<std::mutex> l(g_mu);
        View& v = g_views[h->id];
        if (v.priv && (v.pcw != cw || v.pch != ch || v.cpreset != cfg.centrePreset)) { DeferNgx(v.priv); v.priv = nullptr; v.failed = false; }
        if (!v.priv && !(v.failed && v.pcw == cw && v.pch == ch)) {
            unsigned gameFlags = g_flags[h->id], gameQ = g_quality[h->id];
            p->Set("DLSS.Feature.Create.Flags", (int)gameFlags); p->Set("PerfQualityValue", (int)gameQ);
            unsigned oldP[6];
            for (int i = 0; i < 6; i++) { oldP[i] = GetUI(p, kPresetKeys[i]); if (cfg.centrePreset) p->Set(kPresetKeys[i], cfg.centrePreset); }
            unsigned cr = o_Create(cl, kSR, p, &v.priv);
            for (int i = 0; i < 6; i++) p->Set(kPresetKeys[i], oldP[i]);
            v.cpreset = cfg.centrePreset;
            LOGI("fovdlss: centre preset %u", cfg.centrePreset);
            LOGI("fovdlss: centre DLSS feature for handle %u: %ux%u -> %ux%u, result %08X", h->id, cw, ch, ow, oh, cr);
            if (!Ok(cr)) v.priv = nullptr;
            v.failed = !v.priv;
            v.pcw = cw; v.pch = ch;
        }
        ph = v.priv;
    }
    if (!ph) { restore(); s_skipped++; return orig(cl, h, p, cb); }   // no centre feature: the game's full DLSS
    unsigned r = orig(cl, ph, p, cb);
    if (mvCrop) Barrier(cl, mvCrop, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // composite: centre + upscaled periphery into the game's output (UAV state around the NGX evaluate)
    if (Ok(r)) {
        ID3D12Resource* color = nullptr; ID3D12Resource* mvt = nullptr;
        if (!periph) p->Get("Color", &color);
        p->Get("MotionVectors", &mvt);
        float inRect[4] = {1, 1, 0, 0};
        if (color) { D3D12_RESOURCE_DESC cd = color->GetDesc();
            inRect[0] = (float)rw / (float)cd.Width; inRect[1] = (float)rh / (float)cd.Height;
            inRect[2] = (float)saved[0][0] / (float)cd.Width; inRect[3] = (float)saved[0][1] / (float)cd.Height; }
        if (periph) Barrier(cl, periph, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        unsigned feather = (unsigned)(std::min(ow, oh) * 0.08f);
        CompositeArgs ca{};
        ca.color = periph ? periph : color; ca.inRect = inRect; ca.centre = priv; ca.out = gameOut;
        ca.mv = mvt; ca.renderW = (float)rw; ca.renderH = (float)rh;
        float sxm = 1, sym = 1; p->Get("MV.Scale.X", &sxm); p->Get("MV.Scale.Y", &sym); ca.mvScaleX = sxm; ca.mvScaleY = sym;
        if (mvt) { D3D12_RESOURCE_DESC md = mvt->GetDesc(); float mw = mvLow ? (float)rw : (float)outW, mh = mvLow ? (float)rh : (float)outH;
            ca.mvRect[0] = mw / (float)md.Width; ca.mvRect[1] = mh / (float)md.Height;
            ca.mvRect[2] = (float)saved[4][0] / (float)md.Width; ca.mvRect[3] = (float)saved[4][1] / (float)md.Height;
            if (!mvLow) { ca.mvScaleX *= (float)rw / outW; ca.mvScaleY *= (float)rh / outH; } }   // high-res MVs: output pixels -> render pixels
        ca.taa = cfg.periphTaa && !periph; ca.blend = cfg.taaBlend;
        if (ca.taa) {
            std::lock_guard<std::mutex> l(g_mu);
            View& v = g_views[h->id];
            if (!v.hist[0] || v.hw != outW || v.hh != outH) {
                for (auto& t : v.hist) { DeferRes(t); t = MakeTex(cl, gameOut, outW, outH); }
                v.hw = outW; v.hh = outH; v.hframe = 0;
            }
            ca.histPrev = v.hist[v.hcur]; ca.histNext = v.hist[v.hcur ^ 1];
            ca.histValid = v.hframe > 0 && GetUI(p, "Reset") == 0;
            v.hcur ^= 1; v.hframe++;
            if (!ca.histPrev || !ca.histNext) ca.taa = false;
        }
        if (!ca.taa) { ca.histPrev = nullptr; ca.histNext = nullptr; }
        ca.ox = obx; ca.oy = oby; ca.cw = ow; ca.ch = oh; ca.ow = outW; ca.oh = outH; ca.feather = feather; ca.debug = cfg.debugBorder;
        bool comp = ca.color && Composite(cl, ca);
        if (periph) Barrier(cl, periph, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!comp) {
            // fallback: plain copy of the centre (periphery stale)
            Barrier(cl, priv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Barrier(cl, gameOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = gameOut; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = priv; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cl->CopyTextureRegion(&dst, obx, oby, 0, &src, nullptr);
            Barrier(cl, gameOut, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Barrier(cl, priv, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
    }
    restore();
    s_cropped++;
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 2 || !Ok(r))
        { static std::atomic<int> errs{0}; if (Ok(r) || errs.fetch_add(1) < 5)
          LOGI("fovdlss: cropped evaluate: eye %d, render %ux%u crop %ux%u at (%d,%d) -> %ux%u at (%u,%u) of %ux%u, MV %s-res, result %08X",
               t_eye, rw, rh, cw, ch, bx, by, ow, oh, obx, oby, outW, outH, mvLow ? "low" : "high", r); }
    return r;
}
// ---- host mode (Where Winds Meet VR): the mod has its own NGX hooks (dx12_probe.cpp: second DLSS feature for the right
// eye, evaluated into the shadow command list) and calls in here instead of this module hooking NGX itself. ----------
void HostInit(void* origCreate, void* release) { o_Create = (PFN_Create)origCreate; p_Release = (PFN_Release)release; }
// after a successful NVSDK_NGX_D3D12_CreateFeature (the game's or the mod's own feature)
void HostCreated(unsigned feature, void* params, void* handle) {
    NgxParam* p = (NgxParam*)params; NgxHandle* h = (NgxHandle*)handle; if (!h) return;
    std::lock_guard<std::mutex> l(g_mu);
    g_feature[h->id] = feature;
    g_flags[h->id] = GetUI(p, "DLSS.Feature.Create.Flags");
    g_quality[h->id] = GetUI(p, "PerfQualityValue");
    g_createOutW[h->id] = GetUI(p, "OutWidth");
    g_createOutH[h->id] = GetUI(p, "OutHeight");
}
// in place of the original evaluate; orig = the real NVSDK_NGX_D3D12_EvaluateFeature(_C)
static DXGI_FORMAT DepthSrv(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
struct MvEyeTex { ID3D12Resource* t = nullptr; UINT w = 0, h = 0; DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN; };
static MvEyeTex g_mvEyeTex[4]; static unsigned g_mvEyeRing = 0;
// The game's motion vectors rewritten for this eye's own previous camera, into one of the mod's textures (left in
// NON_PIXEL_SHADER_RESOURCE for the upscaler; the caller puts it back to UNORDERED_ACCESS after the evaluate).
static ID3D12Resource* MvForEye(ID3D12GraphicsCommandList* cl, NgxParam* p) {
    ID3D12Resource* mv = nullptr; ID3D12Resource* depth = nullptr;
    if (!Ok(p->Get("MotionVectors", &mv)) || !mv || !Ok(p->Get("Depth", &depth)) || !depth) return nullptr;
    const D3D12_RESOURCE_DESC md = mv->GetDesc(), dd = depth->GetDesc();
    const DXGI_FORMAT mf = Typed(md.Format), df = DepthSrv(dd.Format);
    if ((mf != DXGI_FORMAT_R16G16_FLOAT && mf != DXGI_FORMAT_R32G32_FLOAT && mf != DXGI_FORMAT_R16G16B16A16_FLOAT) || df == DXGI_FORMAT_UNKNOWN ||
        GetUI(p, "DLSS.Input.MV.Subrect.Base.X") || GetUI(p, "DLSS.Input.MV.Subrect.Base.Y")) {
        static bool said = false; if (!said) { said = true; LOGW("fovdlss: per-eye motion vectors not possible here (mv format %d, depth format %d) - the game's vectors are used", (int)md.Format, (int)dd.Format); }
        return nullptr;
    }
    unsigned rw = GetUI(p, "DLSS.Render.Subrect.Dimensions.Width"), rh = GetUI(p, "DLSS.Render.Subrect.Dimensions.Height");
    if (!rw || !rh) { rw = (unsigned)dd.Width; rh = dd.Height; }
    // the vectors cover the render size (low resolution) or the output size
    const bool low = md.Width <= (UINT64)rw + 8 || (GetUI(p, "DLSS.Feature.Create.Flags") & kMVLowRes) != 0;
    const UINT mw = low ? (rw < md.Width ? rw : (UINT)md.Width) : (UINT)md.Width, mh = low ? (rh < md.Height ? rh : md.Height) : md.Height;
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return nullptr;
    ID3D12Resource* out = nullptr;
    if (InitComposite(dev) && g_psoMvEye) {
        MvEyeTex& x = g_mvEyeTex[g_mvEyeRing++ & 3];
        if (!x.t || x.w != md.Width || x.h != md.Height || x.f != DXGI_FORMAT_R16G16_FLOAT) {
            DeferRes(x.t); x.t = nullptr;
            D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = md.Width; d.Height = md.Height; d.DepthOrArraySize = 1; d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16_FLOAT; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&x.t))) x.t = nullptr;
            x.w = (UINT)md.Width; x.h = md.Height; x.f = DXGI_FORMAT_R16G16_FLOAT;
            if (x.t) LOGI("fovdlss: per-eye motion vectors %ux%u (game's format %d, %s, mv scale %.2f %.2f; depth %llux%u format %d)", x.w, x.h, (int)md.Format, low ? "render size" : "output size", GetF(p, "MV.Scale.X", 1), GetF(p, "MV.Scale.Y", 1), (unsigned long long)dd.Width, dd.Height, (int)dd.Format);
        }
        if (x.t) {
            UINT set = (g_ring++ % kSets) * kPerSet;
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += (SIZE_T)set * g_inc;
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += (UINT64)set * g_inc;
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{}; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
            sd.Format = mf; dev->CreateShaderResourceView(mv, &sd, cpu); cpu.ptr += g_inc;
            sd.Format = df; dev->CreateShaderResourceView(depth, &sd, cpu); cpu.ptr += g_inc;
            sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            for (int i = 0; i < 2; i++) { dev->CreateShaderResourceView(nullptr, &sd, cpu); cpu.ptr += g_inc; }
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{}; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; u.Format = DXGI_FORMAT_R16G16_FLOAT;
            dev->CreateUnorderedAccessView(x.t, nullptr, &u, cpu); cpu.ptr += g_inc;
            u.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; dev->CreateUnorderedAccessView(nullptr, nullptr, &u, cpu);
            ID3D12DescriptorHeap* heaps[] = {g_heap};
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetComputeRootSignature(g_rs);
            cl->SetPipelineState(g_psoMvEye);
            cl->SetComputeRootDescriptorTable(0, gpu);
            float k[48] = {}; memcpy(k, t_mvEye.toGame, 64); memcpy(k + 16, t_mvEye.toEye, 64);
            // the vectors are in units of "mv scale" pixels of the grid they are stored on
            k[32] = (float)mw; k[33] = (float)mh; k[34] = GetF(p, "MV.Scale.X", 1); k[35] = GetF(p, "MV.Scale.Y", 1);
            if (!low) { k[34] *= (float)rw / (float)mw; k[35] *= (float)rh / (float)mh; }   // output-size vectors still count render pixels
            k[36] = (float)rw; k[37] = (float)rh; k[38] = (float)GetUI(p, "DLSS.Input.Depth.Subrect.Base.X"); k[39] = (float)GetUI(p, "DLSS.Input.Depth.Subrect.Base.Y");
            cl->SetComputeRoot32BitConstants(1, 48, k, 0);
            cl->Dispatch((mw + 7) / 8, (mh + 7) / 8, 1);
            Barrier(cl, x.t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            out = x.t;
        }
    }
    dev->Release();
    return out;
}
void SetThreadMvEye(const float* toGame, const float* toEye) {
    t_mvEye.on = toGame && toEye;
    if (t_mvEye.on) { memcpy(t_mvEye.toGame, toGame, 64); memcpy(t_mvEye.toEye, toEye, 64); }
}
unsigned HostEvaluate(void* orig, void* cl, const void* handle, void* params, void* cb) {
    NgxParam* p = (NgxParam*)params; ID3D12GraphicsCommandList* l = (ID3D12GraphicsCommandList*)cl;
    ID3D12Resource* gameMv = nullptr; ID3D12Resource* eyeMv = nullptr;
    if (t_mvEye.on && l && p) {
        bool sr = false; { std::lock_guard<std::mutex> lk(g_mu); auto it = g_feature.find(((const NgxHandle*)handle)->id); sr = it != g_feature.end() && it->second == kSR; }
        if (sr && Ok(p->Get("MotionVectors", &gameMv)) && gameMv) eyeMv = MvForEye(l, p);
        if (eyeMv) { p->Set("MotionVectors", eyeMv); s_mvEye++; } else s_mvEyeSkip++;
    }
    unsigned r = Evaluate((PFN_Eval)orig, l, (const NgxHandle*)handle, p, cb);
    if (eyeMv) { p->Set("MotionVectors", gameMv); Barrier(l, eyeMv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
    return r;
}
void Install() {}   // (host mode: nothing to hook)
Config GetConfig() { std::lock_guard<std::mutex> l(g_mu); return g_cfg; }

void Report() {
    { uint64_t n = s_mvEye.exchange(0), k = s_mvEyeSkip.exchange(0); if (n || k) LOGI("fovdlss: motion vectors per eye - %llu evaluations moved to the eye's own previous camera, %llu left as the game's", (unsigned long long)n, (unsigned long long)k); }
    uint64_t e = s_eval.exchange(0), c = s_cropped.exchange(0), k = s_skipped.exchange(0);
    uint64_t mv = s_moved.exchange(0);
    float c0[2], c1[2]; { std::lock_guard<std::mutex> l(g_mu); c0[0] = g_center[0][0]; c0[1] = g_center[0][1]; c1[0] = g_center[1][0]; c1[1] = g_center[1][1]; }
    if (e) LOGI("fovdlss: %llu NGX evaluates, %llu cropped to the centre (%llu with a moved centre), %llu not DLSS-SR | centre L (%.2f %.2f) R (%.2f %.2f) (10 s)",
                (unsigned long long)e, (unsigned long long)c, (unsigned long long)mv, (unsigned long long)k, c0[0], c0[1], c1[0], c1[1]);
}

}  // namespace fovdlss
