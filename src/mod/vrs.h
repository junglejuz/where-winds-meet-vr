#pragma once
struct ID3D11DeviceContext; struct ID3D11Resource; struct ID3D11DepthStencilView;

namespace so6vr {
// Foveated rendering (NVIDIA VRS). Immediate context, on every render-target bind: enables reduced shading
// in the periphery for the game's scene passes, off for everything else.
void VrsOnSetRT(ID3D11DeviceContext* ctx, ID3D11Resource* rt0, ID3D11DepthStencilView* dsv);
// Makes sure VRS is off before our own passes and at the end of the frame.
void VrsEndOfFrame(ID3D11DeviceContext* ctx);
// Recorded (deferred) scene passes: once per frame on the immediate context, then on every recording context.
void VrsFrame(ID3D11DeviceContext* imm, unsigned sceneW, unsigned sceneH, float p00, float p11);
void VrsOnDefSetRT(ID3D11DeviceContext* c, ID3D11Resource* rt0, ID3D11DepthStencilView* dsv);
void VrsOnDefFinish(ID3D11DeviceContext* c);
bool VrsSceneSize(unsigned& w, unsigned& h);                 // true while the immediate-context path is active
void VrsImmList(ID3D11DeviceContext* imm, bool sceneList);  // before a recorded list is executed
}
