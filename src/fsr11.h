// relink_hook built-in FSR: AMD FSR 3.1.4 upscaler (FidelityFX SDK v1.1.4 shaders, MIT) run as plain D3D11 compute
// passes on the game's own device. No D3D12, no shared resources, no AMD DLLs: works where the D3D12 runtime path
// cannot (Proton / Steam Deck: DXVK and vkd3d-proton do not share textures for this case). Experimental.
//
// Same two points in the game's command stream as DLSS (see dlss.h), different split of the work:
//   capture point: all FSR passes run here (the game's inputs are read in place, so they must be current) into a
//                  private RGBA16F output at the size of the previous frame's target
//   run point:     one fullscreen draw copies that output into the game's target (linear -> gamma when needed)
// The very first frame (and the first after the target size changes) is left to the game's TAA.
#pragma once
#include "dlss.h"

bool  Fsr11_EnsureInit(ID3D11Device* dev); // device checks + shader creation on first use; false if unavailable
bool  Fsr11_Ready();
bool  Fsr11_Failed();
bool  Fsr11_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, bool preserveState);
bool  Fsr11_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState);
void  Fsr11_Release();                     // free the size-dependent textures (FSR not selected any more)
void  Fsr11_GetStatus(char* buf, size_t n);
// GPU time of the FSR passes (capture point), measured with timestamp queries: average over the last ~second of frames,
// and the number of frames measured so far. -1 until the first measurement.
float Fsr11_GpuMs(unsigned long long* frames);
