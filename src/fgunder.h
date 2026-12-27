// relink_hook frame generation underneath ReShade: the finished picture without the game's HUD.
#pragma once
#include <windows.h>
#include <d3d12.h>

// Known are the scene without HUD as the upscaler gave it, the finished picture as the game hands it over (early, HUD in it) and the
// same after ReShade's effects (final). An HDR mod turns the colours into HDR10 when the game draws onto the screen, effects change
// them again: so the scene and the final picture can't be compared. But most of a picture is not HUD, so both changes can be learned
// from the picture itself, as a curve for each colour. What the first curve does not explain is HUD; there the scene, brought into the
// final colours by both curves, takes its place. Everywhere else the result is the final picture itself.
bool FgUnder_Make(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT f);
void FgUnder_Release();                                    // nothing in use on the graphics card
// An HDR mod (RenoDX) fills the back buffer only during Present: before it, the picture of an earlier frame is in there. Then early = final,
// and an effect that changes more than the colour of each dot can count as HUD.
// Records it. All in the COMMON state, before and after; good until the next call. slot: 0..2, not in use on the graphics card.
// nullptr: not made. solid: also how solid the HUD is, 0..1 for each dot.
ID3D12Resource* FgUnder_Run(ID3D12GraphicsCommandList* cl, int slot, ID3D12Resource* scene, ID3D12Resource* early, ID3D12Resource* final, bool behind, ID3D12Resource** solid = nullptr);
