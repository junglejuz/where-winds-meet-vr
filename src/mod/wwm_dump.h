#pragma once
namespace so6vr {
// DumpExeAfterSec = N (config.txt): N seconds after start, write the unpacked wwm.exe image (as mapped in memory)
// to <mod dir>\wwm_dump.bin with a small text index (wwm_dump.txt). 0 = off. Uses ReadProcessMemory on our own
// process (unreadable pages are skipped, never touched directly).
void DumpInstall();
}
