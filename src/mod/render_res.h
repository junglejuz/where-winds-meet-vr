#pragma once
#include <cstdint>

namespace so6vr {

bool RenderResInstall();                                  // hooks the game's graphics-resolution setting
void RenderResSetHmdRecommended(uint32_t w, uint32_t h);  // XR thread: runtime's recommended per-eye size
void RenderResTick();                                     // game thread, once per frame
void RenderResCurrent(uint32_t& w, uint32_t& h);          // the game's current render size
void RenderResOnProjection(int gameW, int gameH, const float ang[4]);   // camera hook: choose the render size, shape the window
bool RenderResLimited(int& askedW, int& askedH, int& gotW, int& gotH); bool RenderResClamped();   // true: the game renders less than it was told
bool RenderResOverride(int& w, int& h);                   // the size the game is told (false: its own window's)

} // namespace so6vr
