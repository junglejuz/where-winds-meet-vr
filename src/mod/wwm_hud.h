#pragma once
#include <d3d11.h>
namespace so6vr {
void WwmHudConfigure();
bool WwmHudOn();
// OMSetRenderTargets (any context): may replace r with `scratch` (UI target as RT0); returns true when the caller
// must clear WwmHudRtv() to transparent right after the bind.
bool WwmHudOnSetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const*& r, ID3D11RenderTargetView** scratch);
ID3D11RenderTargetView* WwmHudRtv();
void WwmHudAfterDraw(ID3D11DeviceContext* c);
void WwmHudBeforeDraw(ID3D11DeviceContext* c);            // deferred contexts: puts blended draws into F on the UI target
void WwmHudOnSetBlend(ID3D11DeviceContext* c, ID3D11BlendState* bs);
void WwmHudClear(ID3D11DeviceContext* ctx);              // immediate context, after Present: UI target transparent for the next frame
void WwmHudOnFinish(ID3D11DeviceContext* c);
bool WwmHudBeginPresent();   // once per Present, before the replay: did this frame draw UI?
ID3D11Texture2D* WwmHudTakeFrame(ID3D11DeviceContext* ctx);
void WwmHudDump(ID3D11Device* dev, ID3D11DeviceContext* ctx);
void WwmHudComposite(ID3D11DeviceContext* ctx, bool useSnap);
void WwmHudReleaseRefs();
void WwmHudReport(char* buf, size_t size);
}
