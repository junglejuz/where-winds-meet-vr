#pragma once
#include <d3d11.h>
namespace so6vr {
// Diagnostics for WWM's render structure and camera (config keys):
//   TraceFrameAtSec = N   at the first Present after N s: record all context calls (immediate + deferred) for two
//                         frames; write the second frame's command lists in execution order with their calls to
//                         <mod dir>\wwm_trace.txt and every constant-buffer upload to wwm_cbdump.bin
//   CameraSearch = 1      afterwards, search the process memory for the first view matrix found and name the C++
//                         class (RTTI) of the objects holding it (appended to wwm_trace.txt)
extern volatile bool g_probeTrace;   // fast gate: recording
void ProbeOnPresent();
void ProbeMap(ID3D11DeviceContext* c, ID3D11Resource* r, void* ptr, int type);
void ProbeUnmap(ID3D11DeviceContext* c, ID3D11Resource* r);
void ProbeCB(ID3D11DeviceContext* c, ID3D11Resource* r, const void* data, unsigned bytes, const char* how);
void ProbeOp(ID3D11DeviceContext* c, const char* op, ID3D11Resource* a = nullptr, ID3D11Resource* b = nullptr);
void ProbeRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv);
void ProbeFinish(ID3D11DeviceContext* c, ID3D11CommandList* cl);
void ProbeExecute(ID3D11DeviceContext* c, ID3D11CommandList* cl);
// Extra diagnostic hooks (constant-buffer binds, D3D11.1 uploads); only when TraceFrameAtSec > 0.
void ProbeInstallExtra(ID3D11DeviceContext* imm, ID3D11DeviceContext* def);
}
