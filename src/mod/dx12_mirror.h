// DX12 two-pass stereo: every command list the game records is recorded a second time into a list of the mod
// ("shadow list"), with the constant-buffer addresses redirected to the mod's own copies. See dx12_mirror.cpp.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <vector>

namespace so6vr {

// > 0 while the mod itself calls command-list methods on this thread: the hooks then only pass the call through.
extern thread_local int t_d12Mirror;
// The shadow of a list the game is recording (null: none, mirroring off, or the list is one of the mod's own).
ID3D12GraphicsCommandList5* D12Shadow(ID3D12GraphicsCommandList* cl);
// The address in the mod's twin of the game's constant buffer (the same address back if there is none).
D3D12_GPU_VIRTUAL_ADDRESS D12Twin(D3D12_GPU_VIRTUAL_ADDRESS va);

// Hooks call these (after the original call).
void D12MirrorOnReset(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso);
void D12MirrorOnClose(ID3D12GraphicsCommandList* cl);
void D12MirrorOnExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists, bool swapchainQueue);
void D12MirrorNewFrame();                 // Present: what was not taken belongs to no frame any more
void D12MirrorHookRest(ID3D12GraphicsCommandList* gl);   // the command-list methods the probe does not hook itself
void D12MirrorEnable(bool on);            // record shadows from now on / stop
bool D12MirrorEnabled();

// Present (render thread): the shadow lists of this frame in the game's submission order. False if the frame
// cannot be drawn again completely (mirroring just started, a list without shadow). Then call Done(false, ...).
bool D12MirrorTakeFrame(std::vector<std::vector<ID3D12CommandList*>>& calls);
// After executing them (or not): the lists go back to the pool once the fence has reached `value`.
void D12MirrorFrameDone(ID3D12Fence* fence, UINT64 value);
// Write the right eye's constants for a region of a game buffer into its twin. cpu = the game's memory.
bool D12TwinWrite(const uint8_t* gameCpu, const uint8_t* data, size_t bytes);
const uint8_t* D12TwinPeek(const uint8_t* gameCpu);
void D12MirrorReport(char* buf, size_t size);

#define D12_PASS(expr) do { if (t_d12Mirror) { expr; return; } } while (0)
#define D12_MIRROR(cl, call) do { if (ID3D12GraphicsCommandList5* s_ = D12Shadow(cl)) { ++t_d12Mirror; s_->call; --t_d12Mirror; } } while (0)

} // namespace so6vr
