// vrkit recorder - D3D11 front-end. Scales both eyes (and optional overlays) into a side-by-side RGBA8
// slot texture shared with the recorder device (NT handle) on the caller's context, then signals a shared
// ID3D11Fence. Used by D3D11 mods and by xrbridge's host (D3D9 / 32-bit games).
#include "vrkit_record_internal.h"
#include "vrkit_record_shader.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <vector>

namespace vrkit { namespace record {
namespace {

template <class T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

constexpr int kSlots = 4;

struct SrvEntry { ID3D11Texture2D* tex; int slice; ID3D11ShaderResourceView* srv; bool enc; };
struct CopyEntry { ID3D11Texture2D* copy = nullptr; ID3D11ShaderResourceView* srv = nullptr; UINT w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; bool enc = false; };

struct Fe11 {
    ID3D11Device* dev = nullptr;
    ID3D11Device5* dev5 = nullptr;
    ID3D11DeviceContext4* ctx4 = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11SamplerState* smp = nullptr;
    ID3D11Fence* fence = nullptr;        // caller side
    ID3D11Fence* fenceRec = nullptr;     // the same fence opened on the recorder device
    uint64_t value = 0;
    struct S { ID3D11Texture2D* tex = nullptr; ID3D11UnorderedAccessView* uav = nullptr; ID3D11Texture2D* rec = nullptr; } s[kSlots];
    detail::Slot slot[kSlots];
    uint32_t gen = ~0u;
    int w = 0, h = 0;
    std::vector<SrvEntry> srvs;
    CopyEntry copies[4];
    bool failed = false;
    bool warnedNoSrv = false;

    void FreeSlots() {
        for (int i = 0; i < kSlots; ++i) { Rel(s[i].uav); Rel(s[i].tex); Rel(s[i].rec); slot[i].recTex = nullptr; slot[i].state = 0; }
    }
    void FreeAll() {
        FreeSlots();
        for (auto& e : srvs) e.srv->Release();
        srvs.clear();
        for (auto& c : copies) { Rel(c.srv); Rel(c.copy); c = CopyEntry{}; }
        Rel(fenceRec); Rel(fence); Rel(smp); Rel(cb); Rel(cs); Rel(ctx4); Rel(dev5); Rel(dev);
        gen = ~0u; value = 0;
    }

    bool Init(ID3D11DeviceContext* ctx) {
        ctx->GetDevice(&dev);
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&dev5)) ||
            FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&ctx4))) {
            detail::Log("D3D11 front-end: ID3D11Device5 / ID3D11DeviceContext4 not available"); return false;
        }
        ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
        HRESULT hr = D3DCompile(detail::kRecordShader, sizeof(detail::kRecordShader) - 1, "vrkit_record", nullptr, nullptr, "main", "cs_5_0",
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (FAILED(hr)) { detail::Log("shader: %s", err ? (const char*)err->GetBufferPointer() : "compile failed"); Rel(err); return false; }
        Rel(err);
        hr = dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
        code->Release();
        if (FAILED(hr)) return false;
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = (sizeof(detail::ShaderConsts) + 15) & ~15u; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb))) return false;
        D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev->CreateSamplerState(&sd, &smp))) return false;
        if (FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void**)&fence))) {
            detail::Log("D3D11 front-end: shared fence not supported"); return false;
        }
        HANDLE h = nullptr;
        if (FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h))) return false;
        ID3D11Device5* r5 = nullptr;
        ID3D11Device* rd = detail::Device();
        hr = rd ? rd->QueryInterface(__uuidof(ID3D11Device5), (void**)&r5) : E_FAIL;
        if (SUCCEEDED(hr)) hr = r5->OpenSharedFence(h, __uuidof(ID3D11Fence), (void**)&fenceRec);
        CloseHandle(h);
        Rel(r5);
        if (FAILED(hr)) { detail::Log("D3D11 front-end: OpenSharedFence 0x%08lx", (unsigned long)hr); return false; }
        return true;
    }

    bool MakeSlots(int W, int H) {
        FreeSlots();
        ID3D11Device1* rd1 = nullptr;
        if (FAILED(detail::Device()->QueryInterface(__uuidof(ID3D11Device1), (void**)&rd1))) return false;
        bool ok = true;
        for (int i = 0; i < kSlots && ok; ++i) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            HRESULT hr = dev->CreateTexture2D(&td, nullptr, &s[i].tex);
            if (FAILED(hr)) { detail::Log("slot texture %dx%d: 0x%08lx", W, H, (unsigned long)hr); ok = false; break; }
            dev->CreateUnorderedAccessView(s[i].tex, nullptr, &s[i].uav);
            IDXGIResource1* r = nullptr; HANDLE h = nullptr;
            if (SUCCEEDED(s[i].tex->QueryInterface(__uuidof(IDXGIResource1), (void**)&r)))
                r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h);
            Rel(r);
            if (!h || FAILED(rd1->OpenSharedResource1(h, __uuidof(ID3D11Texture2D), (void**)&s[i].rec))) { ok = false; }
            if (h) CloseHandle(h);
            slot[i].recTex = s[i].rec; slot[i].w = W; slot[i].h = H; slot[i].state = 0;
        }
        Rel(rd1);
        if (!ok) { FreeSlots(); detail::Log("D3D11 front-end: could not share the slot textures"); }
        return ok;
    }

    // SRV for a source; falls back to a private copy for textures without SHADER_RESOURCE.
    ID3D11ShaderResourceView* Srv(ID3D11DeviceContext* ctx, ID3D11Texture2D* t, int slice, const Rect& rc, int copyIdx, bool& enc, Rect& used, int& tw, int& th) {
        D3D11_TEXTURE2D_DESC d{}; t->GetDesc(&d);
        tw = d.Width; th = d.Height; used = rc;
        if (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
            for (auto& e : srvs) if (e.tex == t && e.slice == slice) { enc = e.enc; return e.srv; }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = (DXGI_FORMAT)detail::SrvFormat(d.Format, enc);
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sd.Texture2DArray.MipLevels = 1; sd.Texture2DArray.FirstArraySlice = slice; sd.Texture2DArray.ArraySize = 1;
            ID3D11ShaderResourceView* v = nullptr;
            if (FAILED(dev->CreateShaderResourceView(t, &sd, &v))) return nullptr;
            if (srvs.size() > 24) { for (auto& e : srvs) e.srv->Release(); srvs.clear(); }   // swapchain recreated many times
            srvs.push_back({t, slice, v, enc});
            return v;
        }
        if (!warnedNoSrv) {
            warnedNoSrv = true;
            detail::Log("D3D11 front-end: source texture has no SHADER_RESOURCE binding (add XR_SWAPCHAIN_USAGE_SAMPLED_BIT); copying each eye first");
        }
        UINT w = rc.w ? rc.w : d.Width, h = rc.h ? rc.h : d.Height;
        CopyEntry& c = copies[copyIdx];
        if (!c.copy || c.w != w || c.h != h || c.fmt != d.Format) {
            Rel(c.srv); Rel(c.copy);
            D3D11_TEXTURE2D_DESC cd{}; cd.Width = w; cd.Height = h; cd.MipLevels = 1; cd.ArraySize = 1; cd.Format = d.Format;
            cd.SampleDesc.Count = 1; cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->CreateTexture2D(&cd, nullptr, &c.copy))) return nullptr;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = (DXGI_FORMAT)detail::SrvFormat(d.Format, c.enc);
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sd.Texture2DArray.MipLevels = 1; sd.Texture2DArray.ArraySize = 1;
            if (FAILED(dev->CreateShaderResourceView(c.copy, &sd, &c.srv))) { Rel(c.copy); return nullptr; }
            c.w = w; c.h = h; c.fmt = d.Format;
        }
        D3D11_BOX box{(UINT)rc.x, (UINT)rc.y, 0, (UINT)rc.x + w, (UINT)rc.y + h, 1};
        ctx->CopySubresourceRegion(c.copy, 0, 0, 0, 0, t, D3D11CalcSubresource(0, slice, d.MipLevels), &box);
        enc = c.enc; used = Rect{0, 0, (int)w, (int)h}; tw = w; th = h;
        return c.srv;
    }
};

Fe11* g_fe = nullptr;

LUID DeviceLuid(ID3D11Device* d) {
    LUID l{};
    IDXGIDevice* x = nullptr;
    if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), (void**)&x))) {
        IDXGIAdapter* a = nullptr;
        if (SUCCEEDED(x->GetAdapter(&a))) { DXGI_ADAPTER_DESC ad{}; a->GetDesc(&ad); l = ad.AdapterLuid; a->Release(); }
        x->Release();
    }
    return l;
}

} // namespace

void SubmitEyesD3D11(ID3D11DeviceContext* ctx, const EyeD3D11& left, const EyeD3D11& right, const FrameInfo& fi,
                     const OverlayD3D11* ov, int nov) {
    if (!ctx || !left.tex || !right.tex || !detail::Wanted()) return;
    if (!g_fe) g_fe = new Fe11();
    Fe11& F = *g_fe;
    if (F.failed) return;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    if (F.dev && F.dev != dev) F.FreeAll();          // device changed (game restarted its renderer)
    dev->Release();

    D3D11_TEXTURE2D_DESC ld{}; left.tex->GetDesc(&ld);
    int eyeW = left.rect.w ? left.rect.w : (int)ld.Width, eyeH = left.rect.h ? left.rect.h : (int)ld.Height;
    int W = 0, H = 0; uint32_t gen = 0;
    if (!F.dev) {
        ID3D11Device* d = nullptr; ctx->GetDevice(&d);
        LUID l = DeviceLuid(d); d->Release();
        if (!detail::Ensure(l, eyeW, eyeH, "d3d11", W, H, gen)) return;
        if (!F.Init(ctx)) { F.FreeAll(); F.failed = true; detail::Log("D3D11 front-end disabled"); return; }
    } else if (!detail::Ensure(DeviceLuid(F.dev), eyeW, eyeH, "d3d11", W, H, gen)) return;

    if (gen != F.gen) {
        for (int i = 0; i < kSlots; ++i) if (F.slot[i].state.load() == 1 || F.slot[i].state.load() == 2) return;   // core still has them
        if (!F.MakeSlots(W, H)) { F.failed = true; return; }
        F.gen = gen; F.w = W; F.h = H;
    }
    int si = detail::TryAcquire(F.slot, kSlots);
    if (si < 0) { detail::NoteSkipped(fi); return; }

    bool encL = false, encR = false;
    Rect uL, uR; int lw, lh, rw, rh;
    ID3D11ShaderResourceView* sL = F.Srv(ctx, left.tex, left.arraySlice, left.rect, 0, encL, uL, lw, lh);
    ID3D11ShaderResourceView* sR = F.Srv(ctx, right.tex, right.arraySlice, right.rect, 1, encR, uR, rw, rh);
    if (!sL || !sR) { detail::Abandon(&F.slot[si]); detail::NoteSkipped(fi); return; }
    detail::ShaderConsts c;
    detail::FillConsts(c, uL, lw, lh, encL, uR, rw, rh, encR, F.w, F.h);
    ID3D11ShaderResourceView* so[2] = {sL, sL};
    for (int k = 0; k < nov && k < 2; ++k) {
        if (!ov[k].tex) continue;
        bool e = false; Rect u; int tw, th;
        ID3D11ShaderResourceView* v = F.Srv(ctx, ov[k].tex, 0, Rect{}, 2 + k, e, u, tw, th);
        if (!v) continue;
        so[k] = v;
        detail::FillOverlay(c, k, ov[k].where, e);
    }
    ctx->UpdateSubresource(F.cb, 0, nullptr, &c, 0, 0);

    // save the compute bindings we touch
    ID3D11ComputeShader* oCs = nullptr; ID3D11ClassInstance* oCi[256]; UINT oNci = 256;
    ctx->CSGetShader(&oCs, oCi, &oNci);
    ID3D11ShaderResourceView* oSrv[4] = {}; ctx->CSGetShaderResources(0, 4, oSrv);
    ID3D11UnorderedAccessView* oUav = nullptr; ctx->CSGetUnorderedAccessViews(0, 1, &oUav);
    ID3D11Buffer* oCb = nullptr; ctx->CSGetConstantBuffers(0, 1, &oCb);
    ID3D11SamplerState* oSmp = nullptr; ctx->CSGetSamplers(0, 1, &oSmp);

    ID3D11ShaderResourceView* srv[4] = {sL, sR, so[0], so[1]};
    ctx->CSSetShader(F.cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 4, srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &F.s[si].uav, nullptr);
    ctx->CSSetConstantBuffers(0, 1, &F.cb);
    ctx->CSSetSamplers(0, 1, &F.smp);
    ctx->Dispatch((F.w + 7) / 8, (F.h + 7) / 8, 1);

    ctx->CSSetShader(oCs, oCi, oNci);
    ctx->CSSetShaderResources(0, 4, oSrv);
    UINT keep = ~0u;
    ctx->CSSetUnorderedAccessViews(0, 1, &oUav, &keep);
    ctx->CSSetConstantBuffers(0, 1, &oCb);
    ctx->CSSetSamplers(0, 1, &oSmp);
    Rel(oCs); for (UINT i = 0; i < oNci; ++i) Rel(oCi[i]);
    for (auto*& p : oSrv) Rel(p);
    Rel(oUav); Rel(oCb); Rel(oSmp);

    uint64_t v = ++F.value;
    F.ctx4->Signal(F.fence, v);
    ctx->Flush();
    detail::Queue(&F.slot[si], F.fenceRec, v, fi);
}

void ShutdownD3D11() {
    if (g_fe) { g_fe->FreeAll(); delete g_fe; g_fe = nullptr; }
}

} } // namespace vrkit::record
