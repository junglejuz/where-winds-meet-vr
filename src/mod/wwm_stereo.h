#pragma once
#include <d3d11.h>
namespace so6vr {
// WWM native stereo by command-list replay.
//
// Messiah records each frame into ~23 deferred command lists. Their constants are NOT baked into the lists: a
// game thread maps ~20 64 KB dynamic constant-buffer rings on the IMMEDIATE context (WRITE_DISCARD), the recording
// workers write into that memory and bind windows of it with *SetConstantBuffers1, and the rings are unmapped
// before the render thread executes the lists. So after the game's own pass (left eye) the same lists can be
// executed again after re-uploading the rings with the camera rows patched for the right eye.
//
// Per-view block (1536 bytes, slot 2): c0-c3 VP (rows), c18 camera position, c19 (near, far, ?, vfov),
// c20 (W, H, 1/W, 1/H), c54-c57 screen-UV VP (0.5 x + 0.5 w), c74-c77 camera-relative VP (VP = VPrel * T(-cam)).
// Copies of these rows also appear in per-object blocks, so the patch replaces every float4 that matches this
// frame's x-rows (VP, VPrel, UV, UVrel) anywhere in the rings.
extern bool g_stereoOn;                       // fast gate: rings/lists are tracked (replay on, or head tracking needs the view)
extern int g_stereoReplay;                    // config StereoReplay: 1 = render the right eye by replay
void StereoOnMap(ID3D11Resource* r, int type, void* ptr);     // immediate context, after the real Map
void StereoOnUnmap(ID3D11Resource* r);                        // immediate context, BEFORE the real Unmap
void StereoOnExecute(ID3D11DeviceContext* ctx, ID3D11CommandList* cl);                  // immediate context, before the real call
void StereoOnCopy(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src);  // immediate context CopyResource
void StereoOnPresent(IDXGISwapChain* sc);                     // render thread, before Present
bool StereoInReplay();
// This frame's composite target (after the game's lists), or null. Used for head-tracked Mono (the back buffer
// holds the previous frame in this game).
ID3D11Texture2D* StereoComposite();
// This frame's main camera as the renderer uploaded it (per-view block): position (c18) and VP rows. Valid after
// StereoOnPresent ran for the frame; false if no per-view block was found.
bool StereoFrameView(float camPos[3], float vp[16]);
void StereoReport(char* buf, size_t size);
void StereoOnImmClearDSV(ID3D11DepthStencilView* d, UINT flags, float z, UINT8 st);
void StereoOnImmClearRTV(ID3D11RenderTargetView* r, const float col[4]);
void StereoOnDefClearDSV();
void StereoOnDefSetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d);   // deferred contexts
void StereoOnDefFinish(ID3D11DeviceContext* c, ID3D11CommandList* cl);
void StereoReleaseRefs();   // before a swapchain resize / recreation: drop references to game textures
}
