// Automatic resolution: keeps the game's old render targets alive for a few frames after a size change.
//
// The game re-creates its render targets at every size change and drops the old set within a few frames. Measured in the
// game at 4K (docs/DEVELOPMENT.md, "Cost of a step"): dropping the full-size set at once (up to about 980 MB) is
// followed, some frames later, by a long frame in which the game's threads wait inside the graphics driver. Dropping
// the same textures about 20 frames later is not. So, only while automatic resolution is on, the mod holds one
// reference on each such texture and lets go 20 frames after the game did, or at once when video memory is short.
#pragma once
#include <d3d11.h>

void RtKeep_Frame(ID3D11Device* dev, bool on); // once per frame on the Present thread; `on`: automatic resolution runs
void RtKeep_Disable(bool off);                 // developer step test: compare with and without

// Bytes of a texture (all mips and slices), close enough for render targets.
inline long long TextureBytes(const D3D11_TEXTURE2D_DESC& d)
{
    const DXGI_FORMAT f = d.Format;
    const UINT bpp = f >= DXGI_FORMAT_R32G32B32A32_TYPELESS && f <= DXGI_FORMAT_R32G32B32A32_SINT ? 16
                   : f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ? 8
                   : f >= DXGI_FORMAT_R8G8_TYPELESS && f <= DXGI_FORMAT_R16_SINT ? 2
                   : f >= DXGI_FORMAT_R8_TYPELESS && f <= DXGI_FORMAT_A8_UNORM ? 1 : 4;
    long long b = 0;
    for (UINT i = 0; i < (d.MipLevels ? d.MipLevels : 1); ++i)
        b += (long long)((d.Width >> i) ? (d.Width >> i) : 1) * ((d.Height >> i) ? (d.Height >> i) : 1);
    return b * bpp * d.ArraySize * d.SampleDesc.Count;
}
