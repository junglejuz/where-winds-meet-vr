// Per-eye temporal state for the stereo replay.
// TAA, temporal AO/reflections etc. keep textures from one frame to the next. The replay renders the right eye
// with the state the LEFT eye just left behind -> ghosting / doubled edges, and the next left frame then
// continues from the right eye's state. Fix: find those "carried" textures (read before they are written within
// a frame) and keep one copy per eye:
//   Present: save T -> L[T]; restore R[T] -> T; replay (right eye); save T -> R[T]; restore L[T] -> T.
// Detection runs on sampled frames: every deferred recording logs the first access to each large 2D texture
// (SRV / UAV bind = read, render target / clear / copy destination = write); the executed lists of a frame
// give the frame's access order.
#include <windows.h>
#include <d3d11.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdio>
#include "log.h"
#include "wwm_history.h"

namespace so6vr {
int g_histMax = 160;  // config StereoHistoryMax
std::atomic<uint64_t> s_overCap{0};
int g_histSwap = 1;   // config StereoHistory: 1 = per-eye copies of carried textures around the replay, 0 = off
namespace {
struct Ev { ID3D11Resource* r; bool write; };
std::atomic<bool> g_rec{false};                 // recording armed (sampled frames)
thread_local std::unordered_map<ID3D11DeviceContext*, std::vector<Ev>> t_ev;   // open recordings on this thread
std::mutex g_mx;
std::unordered_map<ID3D11CommandList*, std::vector<Ev>> g_lists;   // finished recordings (sampled)
std::vector<Ev> g_frame;          // this frame's access sequence (execution order)
int g_frameLists = 0, g_frameMissing = 0;
uint64_t g_presents = 0;
int g_samplesLeft = 0;            // analysis frames still to take in this sampling round
int g_skip = 0;                   // complete frames to skip after arming (lists recorded across the arm point are partial)

struct Slot { ID3D11Resource* res; ID3D11Resource* save[2]; uint64_t bytes; };
std::unordered_set<ID3D11Resource*> g_everReadFirst, g_everWritten;   // within the current sampling round
std::vector<Slot> g_slots;        // carried textures with per-eye copies (res referenced)
std::unordered_set<ID3D11Resource*> g_exclude;
bool g_haveRight = false;         // the right copies hold a real right-eye state
std::atomic<uint64_t> s_found{0}, s_analysed{0}, s_incomplete{0}, s_swaps{0};

bool Big3D(ID3D11Resource* r) {   // volumetric fog / lighting froxels
    D3D11_RESOURCE_DIMENSION d; r->GetType(&d);
    if (d != D3D11_RESOURCE_DIMENSION_TEXTURE3D) return false;
    D3D11_TEXTURE3D_DESC td; static_cast<ID3D11Texture3D*>(r)->GetDesc(&td);
    if (!(td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS))) return false;
    return td.Width >= 32 && td.Height >= 16 && td.Depth >= 8 && td.Usage == D3D11_USAGE_DEFAULT && uint64_t(td.Width) * td.Height * td.Depth <= (16u << 20);
}
bool Big2D(ID3D11Resource* r) {
    D3D11_RESOURCE_DIMENSION d; r->GetType(&d);
    if (d != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    D3D11_TEXTURE2D_DESC td; static_cast<ID3D11Texture2D*>(r)->GetDesc(&td);
    // only textures the renderer draws or computes into: SRV-only ones are streaming / virtual-texture caches
    // (8192x8192 compressed atlases, test 070) and do not depend on the eye
    if (!(td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS))) return false;
    return td.Width >= 256 && td.Height >= 128 && td.SampleDesc.Count == 1 && td.ArraySize <= 2 && td.Usage == D3D11_USAGE_DEFAULT &&
           !(td.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX));
}
ID3D11Resource* ResOf(ID3D11View* v) { ID3D11Resource* r = nullptr; v->GetResource(&r); if (r) r->Release(); return r; }

void Note(ID3D11DeviceContext* c, ID3D11Resource* r, bool write) {
    if (!r) return;
    auto& v = t_ev[c];
    v.push_back({r, write});
}

void Analyse() {
    // first access per resource; carried = first access is a read and it is written later in the frame
    // Across the consecutive sampled frames of a round (ping-pong pairs: read A / write B, next frame swapped):
    // carried = first access was a read in some frame AND it is written in some frame.
    std::unordered_map<ID3D11Resource*, int> first;   // 1 read, 2 write
    for (auto& e : g_frame) { first.emplace(e.r, e.write ? 2 : 1); if (e.write) g_everWritten.insert(e.r); }
    for (auto& kv : first) if (kv.second == 1) g_everReadFirst.insert(kv.first);
    int added = 0;
    for (auto& kv : first) {   // only resources used this frame (alive)
        if (!g_everReadFirst.count(kv.first) || !g_everWritten.count(kv.first) || g_exclude.count(kv.first)) continue;
        bool known = false; for (auto& s : g_slots) if (s.res == kv.first) { known = true; break; }
        if (known || g_slots.size() >= size_t(g_histMax)) { if (!known) s_overCap++; continue; }
        bool is3d = Big3D(kv.first);
        if (!is3d && !Big2D(kv.first)) continue;
        ID3D11Device* dev = nullptr; kv.first->GetDevice(&dev);
        if (!dev) continue;
        if (is3d) {
            D3D11_TEXTURE3D_DESC td; static_cast<ID3D11Texture3D*>(kv.first)->GetDesc(&td);
            D3D11_TEXTURE3D_DESC sd = td; sd.BindFlags = 0; sd.CPUAccessFlags = 0; sd.MiscFlags = 0;
            Slot s3{kv.first, {nullptr, nullptr}, 0}; bool ok3 = true;
            for (int e = 0; e < 2 && ok3; ++e) { ID3D11Texture3D* t = nullptr; if (FAILED(dev->CreateTexture3D(&sd, nullptr, &t))) { D3D11_TEXTURE3D_DESC sd2 = td; sd2.MiscFlags = 0; if (FAILED(dev->CreateTexture3D(&sd2, nullptr, &t))) ok3 = false; } s3.save[e] = t; }
            dev->Release();
            if (!ok3) { for (auto& t : s3.save) if (t) t->Release(); continue; }
            kv.first->AddRef(); s3.bytes = uint64_t(td.Width) * td.Height * td.Depth * 8; g_slots.push_back(s3); added++;
            LOGI("history: per-eye 3D texture %p %ux%ux%u format %d", kv.first, td.Width, td.Height, td.Depth, td.Format);
            continue;
        }
        D3D11_TEXTURE2D_DESC td; static_cast<ID3D11Texture2D*>(kv.first)->GetDesc(&td);
        D3D11_TEXTURE2D_DESC sd = td; sd.BindFlags = 0; sd.CPUAccessFlags = 0; sd.MiscFlags &= D3D11_RESOURCE_MISC_TEXTURECUBE;
        // typeless/depth formats copy fine between identical descs; keep the bind flags when a plain copy target is refused
        Slot s{kv.first, {nullptr, nullptr}, 0};
        bool ok = true;
        for (int e = 0; e < 2 && ok; ++e) {
            ID3D11Texture2D* t = nullptr;
            if (FAILED(dev->CreateTexture2D(&sd, nullptr, &t))) { D3D11_TEXTURE2D_DESC sd2 = td; sd2.MiscFlags &= D3D11_RESOURCE_MISC_TEXTURECUBE; if (FAILED(dev->CreateTexture2D(&sd2, nullptr, &t))) ok = false; }
            s.save[e] = t;
        }
        dev->Release();
        if (!ok) { for (auto& t : s.save) if (t) t->Release(); continue; }
        kv.first->AddRef();
        s.bytes = uint64_t(td.Width) * td.Height * td.ArraySize * 8;
        g_slots.push_back(s);
        added++;
        LOGI("history: per-eye texture %p %ux%u format %d array %u mips %u bind 0x%x", kv.first, td.Width, td.Height, td.Format, td.ArraySize, td.MipLevels, td.BindFlags);
    }
    if (added) { s_found += added; g_haveRight = false; }
    s_analysed++;
}
} // namespace

bool HistSampling() { return g_rec.load() || g_samplesLeft > 0; }
void HistExclude(ID3D11Resource* r) { if (r) g_exclude.insert(r); }

// ---- recording (any thread; deferred contexts while armed) ----
bool HistRecording() { return g_rec.load(std::memory_order_relaxed); }
void HistRead(ID3D11DeviceContext* c, ID3D11View* v) { if (v) Note(c, ResOf(v), false); }
void HistWrite(ID3D11DeviceContext* c, ID3D11View* v) { if (v) Note(c, ResOf(v), true); }
void HistReadWrite(ID3D11DeviceContext* c, ID3D11View* v) { if (v) { ID3D11Resource* r = ResOf(v); Note(c, r, false); Note(c, r, true); } }
void HistReadRes(ID3D11DeviceContext* c, ID3D11Resource* r) { Note(c, r, false); }
void HistWriteRes(ID3D11DeviceContext* c, ID3D11Resource* r) { Note(c, r, true); }
void HistOnFinish(ID3D11DeviceContext* c, ID3D11CommandList* cl) {
    auto it = t_ev.find(c);
    if (it == t_ev.end()) return;
    if (cl && g_rec.load()) { std::lock_guard<std::mutex> lk(g_mx); g_lists[cl] = std::move(it->second); }
    t_ev.erase(it);
}
// immediate context (render thread)
void HistOnExecute(ID3D11CommandList* cl) {
    if (!g_samplesLeft) return;
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_lists.find(cl);
    g_frameLists++;
    if (it == g_lists.end()) { g_frameMissing++; return; }
    g_frame.insert(g_frame.end(), it->second.begin(), it->second.end());
    g_lists.erase(it);
}
bool g_internal = false;   // the mod's own work at Present (eye copies, replay, HUD composite): not game accesses
void HistSetInternal(bool on) { g_internal = on; }
bool HistIsInternal() { return g_internal; }
void HistImmCopy(ID3D11Resource* dst, ID3D11Resource* src) {
    if (!g_samplesLeft || g_internal) return;
    std::lock_guard<std::mutex> lk(g_mx);
    g_frame.push_back({src, false}); g_frame.push_back({dst, true});
}

// Present (render thread), before the replay logic: close the frame's sample, re-arm.
void HistOnPresent() {
    ++g_presents;
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_samplesLeft > 0) {
        // a frame is usable when every executed list was recorded while armed
        if (g_frameLists > 0 && g_frameMissing == 0) { if (g_skip > 0) g_skip--; else { Analyse(); g_samplesLeft--; } }
        else if (g_frameLists > 0) s_incomplete++;
        if (g_samplesLeft == 0 || s_incomplete.load() > 40) { g_samplesLeft = 0; g_rec = false; g_lists.clear(); s_incomplete = 0; }
    } else if (g_histSwap && (g_presents % 300 == 120 || (g_slots.empty() && g_presents % 60 == 30))) {
        g_rec = true; g_samplesLeft = 4; g_skip = 1; g_everReadFirst.clear(); g_everWritten.clear();   // arm: the next frames' lists are recorded with access logs
    }
    g_frame.clear(); g_frameLists = 0; g_frameMissing = 0;
}

// Around the replay (render thread, immediate context, game state already reset by the replay).
void HistBeforeReplay(ID3D11DeviceContext* ctx) {
    if (!g_histSwap) return;
    for (auto& s : g_slots) {
        ctx->CopyResource(s.save[0], s.res);                 // left eye's state after the game pass
        if (g_haveRight) ctx->CopyResource(s.res, s.save[1]);   // right eye's state from its last frame
    }
    if (!g_slots.empty()) s_swaps++;
}
void HistAfterReplay(ID3D11DeviceContext* ctx) {
    if (!g_histSwap) return;
    for (auto& s : g_slots) {
        ctx->CopyResource(s.save[1], s.res);
        ctx->CopyResource(s.res, s.save[0]);
    }
    if (!g_slots.empty()) g_haveRight = true;
}

// The right-eye copies are out of date (no replay for a while, e.g. alternate-eye rendering): start them afresh.
void HistDropRight() { g_haveRight = false; }
void HistReleaseAll() {
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto& s : g_slots) { s.res->Release(); for (auto& t : s.save) if (t) t->Release(); }
    g_slots.clear(); g_haveRight = false; g_exclude.clear(); g_everReadFirst.clear(); g_everWritten.clear(); g_lists.clear(); g_frame.clear();
}

void HistReport(char* buf, size_t size) {
    uint64_t bytes = 0; for (auto& s : g_slots) bytes += s.bytes;
    snprintf(buf, size, "history: %zu per-eye textures (~%llu MB per copy set, %llu candidates over the cap), %llu sampled frames analysed, %llu swaps",
             g_slots.size(), (unsigned long long)(bytes >> 20), (unsigned long long)s_overCap.exchange(0), (unsigned long long)s_analysed.exchange(0), (unsigned long long)s_swaps.exchange(0));
}
} // namespace so6vr
