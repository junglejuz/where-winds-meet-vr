#pragma once
#include <d3d11.h>
namespace so6vr {
bool HistRecording();
void HistRead(ID3D11DeviceContext* c, ID3D11View* v);
void HistWrite(ID3D11DeviceContext* c, ID3D11View* v);
void HistReadWrite(ID3D11DeviceContext* c, ID3D11View* v);
void HistReadRes(ID3D11DeviceContext* c, ID3D11Resource* r);
void HistWriteRes(ID3D11DeviceContext* c, ID3D11Resource* r);
void HistOnFinish(ID3D11DeviceContext* c, ID3D11CommandList* cl);
void HistOnExecute(ID3D11CommandList* cl);
void HistSetInternal(bool on);
bool HistIsInternal();
void HistImmCopy(ID3D11Resource* dst, ID3D11Resource* src);
void HistOnPresent();
void HistExclude(ID3D11Resource* r);
void HistBeforeReplay(ID3D11DeviceContext* ctx);
void HistAfterReplay(ID3D11DeviceContext* ctx);
void HistReleaseAll();
void HistDropRight();
void HistReport(char* buf, size_t size);
}
