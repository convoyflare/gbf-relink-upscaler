// relink_hook XeSS: Intel XeSS Super Resolution (XeSS SDK 3.0.2, libxess.dll 2.0.2 next to dinput8.dll).
// Same two points in the game's command stream and the same DlssCapture inputs as DLSS / FSR (see dlss.h).
// Intel's D3D11 XeSS runs on Intel Arc only, so the D3D12 XeSS (any GPU with SM 6.4 / DP4a) runs on our own D3D12
// device on the game's adapter, with textures and a fence shared with the game's D3D11 device - the same bridge as
// the AMD FSR runtime (fsr.cpp). Not available under Wine / Proton.
#pragma once
#include "dlss.h"

// libxess.dll can be left out: without it, or under Wine / Proton, XeSS is not offered and a saved mode=xess works
// like Automatic. A file that is there but damaged or not Intel's is a real failure (Xess_Failed).
enum XessOffer { kXessOffered, kXessNotInstalled, kXessNoProton };
XessOffer Xess_Offer();                    // decided once per session; does not wait or load anything
bool Xess_EnsureInit(ID3D11Device* dev);   // D3D12 device + libxess.dll on first use; false if unavailable
bool Xess_Ready();
bool Xess_Failed();
bool Xess_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, bool preserveState);
bool Xess_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState); // false: no capture or failure
void Xess_ReleaseFeature();                // free the XeSS context and textures (XeSS not selected any more)
bool Xess_AutoRange(double* minScale, double* maxScale); // render-scale range the context for automatic resolution accepts
void Xess_GetStatus(char* buf, size_t n);
float Xess_GpuMs();                        // XeSS GPU time per frame on its D3D12 queue, ms (average of 60 frames; 0 until measured)

struct XessSettings {
    int mode;                              // DlssMode indices (kDlssDLAA = XeSS Native AA)
    int sharpenPct;                        // 0 = off, 1..100: the mod's RCAS sharpening after XeSS
};
void Overlay_GetXessSettings(XessSettings* s);
