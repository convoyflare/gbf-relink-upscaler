// "Sharpening while things move": RCAS with one strength for still parts of the picture and another for moving parts,
// chosen per pixel from the game's motion vectors. Shared by DLSS, FSR and XeSS; only used when the two strengths
// differ (otherwise each upscaler's own sharpening runs, as before).
#pragma once
#include <d3d11.h>

struct MotionSharpIn {
    ID3D11Texture2D* color;     // upscaled picture, RGBA8 with SRV (null: a copy of `output` is used)
    ID3D11Texture2D* motion;    // R16G16_FLOAT with SRV, UV units; the render area is its top-left renderW x renderH
    UINT renderW, renderH, outW, outH;
    int stillPct, movingPct;    // 0 = no sharpening .. 100
};
// Writes the sharpened picture into `output`. Changes compute state: call it where that is allowed (private context
// state, or before a ClearState). False: not available, nothing was written.
bool MotionSharp_Run(ID3D11Device* dev, ID3D11DeviceContext* imm, const MotionSharpIn& in, ID3D11Resource* output);
void MotionSharp_Release();     // size-dependent textures and views
