// relink_hook frame generation: the scene the way it looks behind the game's HUD.
#pragma once
#include <windows.h>
#include <d3d12.h>

// The game blurs the scene behind some parts of its HUD (the quest text in the top right corner). A generator that only
// knows the sharp scene draws that corner sharp, with outlines of the old picture on top: next to the real pictures it
// flickers as soon as the camera moves. So the generator gets the scene with the same blur in the same places, and what
// the HUD adds on top is only its text and colour again.
bool FgBehind_Ready(ID3D12Device* dev);                    // its programs: takes a moment the first time, any thread, one at a time
// hud: also makes a picture of the HUD alone, for a generator that takes one.
bool FgBehind_Make(ID3D12Device* dev, UINT w, UINT h, bool hud); // for pictures of this size; false: goes on without it
void FgBehind_Release();                                   // nothing in use on the graphics card
// Records it: a copy of `scene` (the picture without HUD), blurred where `final` (with HUD) shows it blurred, and the HUD
// alone: final = hud.rgb + (1 - hud.a) * scene. All in the COMMON state, before and after; the results are good until the
// next call. scene nullptr: not made, take the sharp one; hud nullptr: not made. `slot`: 0..2, not in use on the graphics card.
struct FgBehind { ID3D12Resource *scene, *hud; };
FgBehind FgBehind_Run(ID3D12GraphicsCommandList* cl, int slot, ID3D12Resource* scene, ID3D12Resource* final);

// The game does not have its HUD by itself, but the scene and the finished picture are known:  finished = hud + (1 - opacity) * scene.
// Taken is the smallest opacity with which a colour exists that gives exactly the finished picture, so what lies under a
// see-through panel still moves with the scene. Text and icons count as solid: white over a bright wall would come out nearly
// see-through that way. (HLSL, h: scene, f: finished picture)
#define FG_OPACITY_HLSL "float Opacity(float3 h, float3 f) { float3 d = f - h; if (all(abs(d) < 1.5 / 255)) return 0; " \
    "float3 low = d < 0 ? -d / max(h, 1e-4) : d / max(1 - h, 1e-4); " \
    "return lerp(saturate(max(low.x, max(low.y, low.z))), 1, smoothstep(0.02, 0.10, max(d.x, max(d.y, d.z)))); }\n" // clearly brighter: solid
