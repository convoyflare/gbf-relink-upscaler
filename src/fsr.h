// relink_hook FSR: AMD FidelityFX Super Resolution (FSR 3.1 on any GPU, FSR 4 where the AMD runtime supports it).
// Same two points in the game's command stream as DLSS (see dlss.h); the inputs are the same DlssCapture.
// FSR only has a D3D12 runtime, so it runs on our own D3D12 device on the game's adapter: the inputs/output are
// D3D12 textures shared with the game's D3D11 device, synchronised with one shared fence (D3D11 signals after the
// capture copies, D3D12 waits, runs FSR, signals; D3D11 waits before copying the result over the game's target).
#pragma once
#include "dlss.h"

bool Fsr_EnsureInit(ID3D11Device* dev);    // D3D12 device + FidelityFX loader on first use; false if unavailable
bool Fsr_Ready();
bool Fsr_Failed();
float Fsr_AmdGpuMs();        // AMD runtime: FSR GPU time on its D3D12 queue, ms (average of 60 frames; 0 otherwise)
bool Fsr_BuiltinActive();   // the built-in D3D11 port is the one running (it times its own GPU work)
bool Fsr_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, bool preserveState);
bool Fsr_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState); // false: no capture or failure
void Fsr_ReleaseFeature();                 // free the FSR context and textures (FSR not selected any more)
void Fsr_GetStatus(char* buf, size_t n);
int  Fsr_GetVersions(const char** names, int max); // FSR versions the AMD runtime offers on this GPU (after init)
