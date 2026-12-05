#pragma once
#include <string>
namespace so6vr {
// %LOCALAPPDATA%\WWMVR: config.txt, wwmvr.log, openxr_loader.dll, captures. Never the game folder (its resource
// check reacts to unknown DLLs there).
const std::wstring& ModDir();
}
