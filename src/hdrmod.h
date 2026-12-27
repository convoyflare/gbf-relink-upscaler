// HDR mods that run on top of ReShade (RenoDX, renodx-*.addon64). Such a mod turns the game's 8-bit pictures into 16-bit
// float ones and stores what is brighter than white as values above 1, in the same gamma-like coding as before. Without the
// code here (seen in the test program): DLSS / FSR / XeSS refuse the 16-bit target below full size, so the game's rough
// enlargement stays; at full size the TAA draw is not recognised; and pictures smaller than the screen stay 8-bit (RenoDX
// converts by the size of the screen), which cuts everything brighter than white off.
//   - small pictures: made 16-bit float when the game creates them (HdrMod_HookDevice)
//   - around the upscaler: brightness above 0.5 is folded into 0.5 .. 1 before it and unfolded after it, so every upscaler
//     (and the sharpening) works on a normal 0 .. 1 picture
// Nothing here does anything without such a mod: HdrMod_On() is false then.
#pragma once
#include <windows.h>
#include <d3d11.h>

bool HdrMod_On();
inline DXGI_FORMAT HdrMod_Format() { return HdrMod_On() ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; } // the upscalers' pictures
inline bool HdrMod_Is16(DXGI_FORMAT f) { return HdrMod_On() && (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS); }
// Looks for the HDR mod and hooks the real device's texture and view creation if there is one. patch: hook.cpp's PatchSlot.
void HdrMod_HookDevice(ID3D11Device* dev, bool (*patch)(void** vt, int slot, void* fn));
// Immediate context. preserve as for the upscalers (dlss.h). Returned pictures belong to this file.
ID3D11Resource* HdrMod_Fold(ID3D11DeviceContext* imm, ID3D11Resource* color, bool preserve);     // the upscaler's input, null: failed
ID3D11Resource* HdrMod_Target(ID3D11DeviceContext* imm, ID3D11Resource* output);                 // where the upscaler writes, null: failed
bool HdrMod_Unfold(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserve);             // that picture into the game's target
void HdrMod_Release();                                                                            // no upscaler any more: gives the pictures' memory back
// sRGB coding -> linear light, for the built-in FSR (no 16-bit float format decodes by itself). Changes the compute state.
bool HdrMod_ToLinear(ID3D11DeviceContext* imm, ID3D11ShaderResourceView* from, ID3D11UnorderedAccessView* to, UINT w, UINT h);
