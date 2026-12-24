// Input textures that are larger than the picture in them. With automatic resolution they stay at the largest render size, so a step
// makes nothing anew; the picture lies in their top left corner, and beside it is what a larger one left there.
//
// AMD's FSR works in blocks of 8x8 pixels and sends the depth along the motion of whole blocks, also where they stick out of the
// picture (measured without the game, FSR 3.1 on NVIDIA: at 1114x626 the motion of the 6 pixels beside it changed the picture far inside; at sizes
// that are a multiple of 8, nothing did). So FSR's inputs, and frame generation's, are emptied at every step (Blank), as if just made.
//
// XeSS reads up to 2 pixels of depth and motion beside the picture (measured without the game, libxess 2.0.2, 3840x2160 output, at 85, 58 and
// 33 %: other values there change the picture along its right and bottom edge; with 2 repeated pixels nothing does any more, and
// what is beside the colour never matters). So the last column and row of both are repeated kMargin times.
#pragma once
#include <d3d11.h>
#include <algorithm>
#include "overlay.h"

inline void Blank(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* t) // needs D3D11_BIND_RENDER_TARGET
{
    const float none[4] = {}; ID3D11RenderTargetView* v = nullptr;
    if (t && SUCCEEDED(dev->CreateRenderTargetView(t, nullptr, &v))) { imm->ClearRenderTargetView(v, none); v->Release(); }
}

constexpr UINT kMargin = 2;
inline UINT WithMargin(UINT size, UINT texture) { return (std::min)(size + kMargin, texture); }

// Copies the whole of `src` to the top left corner of `dst` (dstW x dstH), then the margin of its w x h picture.
inline void CopyWithMargin(ID3D11DeviceContext* imm, ID3D11Resource* dst, UINT dstW, UINT dstH, ID3D11Resource* src, UINT w, UINT h)
{
    imm->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, nullptr);
    if (!w || !h) return;
    const D3D11_BOX col{ w - 1, 0, 0, w, h, 1 }, row{ 0, h - 1, 0, w, h, 1 }, corner{ w - 1, h - 1, 0, w, h, 1 };
    const UINT right = WithMargin(w, dstW), bottom = WithMargin(h, dstH);
    for (UINT x = w; x < right; ++x) imm->CopySubresourceRegion(dst, 0, x, 0, 0, src, 0, &col);
    for (UINT y = h; y < bottom; ++y) {
        imm->CopySubresourceRegion(dst, 0, 0, y, 0, src, 0, &row);
        for (UINT x = w; x < right; ++x) imm->CopySubresourceRegion(dst, 0, x, y, 0, src, 0, &corner);
    }
}

#ifdef RELINK_DEV
// RELINK_TEST_BESIDE=1: rubbish beside the picture before it is copied in: the upscaled picture has to stay the same.
// =2: also over the margin, or after the inputs were emptied (`after`): shows that the test would see it. To find out what an upscaler reads there:
// RELINK_TEST_BESIDE_FROM=<n>: only from n pixels beside the picture on; RELINK_TEST_BESIDE_ONLY=<value in hex>: only the input that gets it.
inline void TestBeside(ID3D11DeviceContext* imm, ID3D11Resource* dst, UINT dstW, UINT dstH, UINT w, UINT h, UINT32 value, bool after = false)
{
    static int on = -1;
    if (on < 0) { char e[4] = ""; on = GetEnvironmentVariableA("RELINK_TEST_BESIDE", e, sizeof(e)) ? e[0] - '0' : 0; }
    if (on != 1 + after) return;
    static UINT from = 0; static UINT32 only = 0; static bool asked = false;
    if (!asked) { asked = true; char e[16] = ""; if (GetEnvironmentVariableA("RELINK_TEST_BESIDE_FROM", e, sizeof(e))) from = (UINT)atoi(e); if (GetEnvironmentVariableA("RELINK_TEST_BESIDE_ONLY", e, sizeof(e))) only = (UINT32)strtoul(e, nullptr, 16); }
    if (only && only != value) return;
    static int said = 0; if (said++ < 3) Log("test: rubbish beside the %ux%u picture in the %ux%u texture%s", w, h, dstW, dstH, after ? ", margin included" : "");
    static UINT32 fill[8192 * 32]; for (UINT32& v : fill) v = value; // 4 bytes per pixel: all the input textures
    const auto paint = [&](UINT x0, UINT y0, UINT y1) {
        for (UINT y = y0; x0 < dstW && dstW <= 8192 && y < y1; y += 32) { const D3D11_BOX b{ x0, y, 0, dstW, (std::min)(y + 32, y1), 1 }; imm->UpdateSubresource(dst, 0, &b, fill, dstW * 4, 0); }
    };
    paint(w + from, 0, h); paint(0, h + from, dstH); // right of the picture, below it
}
#endif
