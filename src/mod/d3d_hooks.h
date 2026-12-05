#pragma once

namespace so6vr {

// Installs the bootstrap hooks (LoadLibraryExW + DXGI factory creation).
// D3D11 device, swapchain and context hooks are installed lazily as the game creates them.
bool InstallD3DHooks();
void RemoveD3DHooks();
// Hook CreateSwapChain* of a DXGI factory the game created (called from the proxy exports).
void HookFactory(void* factory);

} // namespace so6vr
