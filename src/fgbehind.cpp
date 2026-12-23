// relink_hook frame generation: the scene the way it looks behind the game's HUD (see fgbehind.h).
//
// Measured in the game (2026-12-23, 4K): behind the quest text it shows a shrunk copy of the scene, between half and about
// a third of the size, more in the middle than at the edges. The rest of the HUD (compass, key hints, portraits) is plain
// see-through or solid. Four steps, all on the graphics card:
//   Quarter  the scene at a quarter of its size
//   Tiles    16x16 pixels with HUD in them: how well does the sharp scene explain the finished picture, how well does the
//            scene at five strengths of blur? Compared are the differences between neighbouring pixels, each one counted
//            only up to a limit: the colour of a panel does not matter, and text in front weighs the same for all.
//   Level    the best strength for each tile, together with the tiles around it
//   Apply    the scene with that blur, where the finished picture differs from the scene at all; and the HUD alone, if wanted
#define WIN32_LEAN_AND_MEAN
#include "fgbehind.h"
#include "overlay.h"
#include <d3dcompiler.h>
#include <cstring>
#include <initializer_list>

namespace {
const char* kShader = FG_OPACITY_HLSL R"HLSL(
#define RS "DescriptorTable(SRV(t0, numDescriptors = 5), UAV(u0, numDescriptors = 2)), RootConstants(num32BitConstants = 8, b0), StaticSampler(s0, filter = FILTER_MIN_MAG_MIP_LINEAR, addressU = TEXTURE_ADDRESS_CLAMP, addressV = TEXTURE_ADDRESS_CLAMP)"
cbuffer C : register(b0) { float2 inv; float2 invQ; uint2 tiles; uint hud; uint pad; }; // one pixel, one pixel in the quarter picture's coordinates
SamplerState sm : register(s0);
Texture2D<float4> tScene : register(t0); Texture2D<float4> tFinal : register(t1); Texture2D<float4> tQuarter : register(t2);
Texture2D<float4> tA : register(t3); Texture2D<float4> tB : register(t4);

static const float kLevel[6] = { 0, 1, 1.25, 1.5, 1.75, 2 };                // 0 sharp, 1 half size, 2 quarter size (soft)
float3 S(float2 edge) { return tScene.SampleLevel(sm, edge * inv, 0).rgb; } // at a corner of four pixels: their mean
float3 Half(float2 p) {                                                     // the scene at half size, enlarged again
    const float2 k = floor(p * 0.5) * 2 + 1, o = k + ((p + 1 - k) * 4 - 2);
    return (9 * S(k) + 3 * S(float2(o.x, k.y)) + 3 * S(float2(k.x, o.y)) + S(o)) / 16;
}
float3 Quart(float2 p) {
    const float2 u = (p + 0.5) * invQ, d = 2 * invQ;
    return (tQuarter.SampleLevel(sm, u - d, 0) + tQuarter.SampleLevel(sm, u + d, 0) + tQuarter.SampleLevel(sm, u + float2(d.x, -d.y), 0) + tQuarter.SampleLevel(sm, u + float2(-d.x, d.y), 0)).rgb / 4;
}
bool Hud(uint2 p) { return any(abs(tFinal[p].rgb - tScene[p].rgb) >= 1.5 / 255); }

RWTexture2D<float4> oQuarter : register(u0);
[RootSignature(RS)] [numthreads(8, 8, 1)] void Quarter(uint3 id : SV_DispatchThreadID) {
    const float2 p = id.xy * 4;
    oQuarter[id.xy] = float4((S(p + float2(1, 1)) + S(p + float2(3, 1)) + S(p + float2(1, 3)) + S(p + float2(3, 3))) / 4, 1);
}

RWTexture2D<float4> oA : register(u0); RWTexture2D<float4> oB : register(u1);
groupshared uint gAny, gSum[6]; groupshared float4 gLum[256];               // finished, sharp, half, quarter
float Lum(float3 c) { return dot(c, float3(0.3, 0.59, 0.11)) * 255; }
[RootSignature(RS)] [numthreads(16, 16, 1)] void Tiles(uint3 id : SV_DispatchThreadID, uint3 t : SV_GroupThreadID, uint i : SV_GroupIndex, uint3 g : SV_GroupID) {
    if (i == 0) gAny = 0;
    if (i < 6) gSum[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (Hud(id.xy)) InterlockedOr(gAny, 1);
    GroupMemoryBarrierWithGroupSync();
    if (gAny) gLum[i] = float4(Lum(tFinal[id.xy].rgb), Lum(tScene[id.xy].rgb), Lum(Half(id.xy)), Lum(Quart(id.xy)));
    GroupMemoryBarrierWithGroupSync();
    if (gAny) {
        const float4 dx = t.x < 14 ? gLum[i + 2] - gLum[i] : 0, dy = t.y < 14 ? gLum[i + 32] - gLum[i] : 0;
        for (uint n = 0; n < 6; ++n) {
            const float l = kLevel[n], a = saturate(l), b = saturate(l - 1);
            const float2 v = lerp(lerp(float2(dx.y, dy.y), float2(dx.z, dy.z), a), float2(dx.w, dy.w), b), e = min(abs(float2(dx.x, dy.x) - v), 6);
            InterlockedAdd(gSum[n], (uint)((e.x + e.y) * 256));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (i == 0) {
        const float k = 1.0 / (256.0 * 256.0), more = 0.15;                   // blurred only when it is clearly the better explanation
        oA[g.xy] = gAny ? float4(gSum[0] * k, gSum[1] * k + more, gSum[2] * k + more, gSum[3] * k + more) : 0;
        oB[g.xy] = gAny ? float4(gSum[4] * k + more, gSum[5] * k + more, 0, 1) : 0;
    }
}

RWTexture2D<float> oLevel : register(u0);
[RootSignature(RS)] [numthreads(8, 8, 1)] void Level(uint3 id : SV_DispatchThreadID) {
    float level = 0;
    if (tB[id.xy].w > 0) {
        float4 a = 0; float2 b = 0;
        for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x) {
            const int2 p = clamp((int2)id.xy + int2(x, y), 0, (int2)tiles - 1); const float w = exp(-0.5 * (x * x + y * y));
            a += w * tA[p]; b += w * tB[p].xy;
        }
        const float c[6] = { a.x, a.y, a.z, a.w, b.x, b.y }; float best = c[0];
        for (uint n = 1; n < 6; ++n) if (c[n] < best) { best = c[n]; level = kLevel[n]; }
    }
    oLevel[id.xy] = level / 2;
}

RWTexture2D<unorm float4> oScene : register(u0); RWTexture2D<unorm float4> oHud : register(u1);
[RootSignature(RS)] [numthreads(8, 8, 1)] void Apply(uint3 id : SV_DispatchThreadID) {
    float3 c = tScene[id.xy].rgb;
    const float l = tA[id.xy / 16].x * 2;
    if (l > 0 && Hud(id.xy)) c = lerp(lerp(c, Half(id.xy), saturate(l)), Quart(id.xy), saturate(l - 1));
    c = round(c * 255) / 255;                                               // as it is stored
    oScene[id.xy] = float4(c, 1);
    if (hud) { const float3 f = tFinal[id.xy].rgb; const float a = round(Opacity(c, f) * 255) / 255; oHud[id.xy] = a > 0 ? float4(f - (1 - a) * c, a) : 0; }
}
)HLSL";

constexpr int kSlots = 3, kSteps = 4, kTable = 7;     // a table: t0..t4, u0, u1
ID3D12Device* g_dev = nullptr; UINT g_w = 0, g_h = 0, g_step = 0;
ID3D12RootSignature* g_root = nullptr; ID3D12PipelineState* g_pso[kSteps] = {}; ID3D12DescriptorHeap* g_heap = nullptr;
enum { kQuarter, kA, kB, kLevelMap, kScene, kHud, kTextures };
ID3D12Resource* g_tex[kTextures] = {};
bool g_ok = false;
template <class T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

void Barriers(ID3D12GraphicsCommandList* cl, std::initializer_list<ID3D12Resource*> r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER v[4]; UINT n = 0;
    for (ID3D12Resource* x : r) { v[n] = {}; v[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; v[n].Transition = { x, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b }; ++n; }
    cl->ResourceBarrier(n, v);
}

bool MakeProgram()                                // once
{
    static bool tried = false; if (tried) return g_pso[kSteps - 1] != nullptr; tried = true;
    [[maybe_unused]] const ULONGLONG t0 = GetTickCount64();
    static const char* const kName[kSteps] = { "Quarter", "Tiles", "Level", "Apply" };
    HRESULT hr = S_OK; ID3DBlob* err = nullptr;
    for (int i = 0; i < kSteps && SUCCEEDED(hr); ++i) {
        ID3DBlob* cs = nullptr; Drop(err);
        hr = D3DCompile(kShader, strlen(kShader), "relink_fgbehind", nullptr, nullptr, kName[i], "cs_5_0", 0, 0, &cs, &err);
        if (SUCCEEDED(hr) && !g_root) hr = g_dev->CreateRootSignature(0, cs->GetBufferPointer(), cs->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&g_root);
        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_root; pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
            hr = g_dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_pso[i]);
        }
        Drop(cs);
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kSlots * kSteps * kTable; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(hr)) hr = g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&g_heap);
    g_step = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (FAILED(hr)) { Log("frame generation: blurred panels are left as they are (0x%08X)%s%.200s", (unsigned)hr, err ? ": " : "", err ? (const char*)err->GetBufferPointer() : ""); for (auto& p : g_pso) Drop(p); Drop(g_heap); Drop(g_root); }
    Drop(err);
    LogDev("frame generation: the programs for blurred panels took %llu ms", GetTickCount64() - t0);
    return SUCCEEDED(hr);
}
} // namespace

bool FgBehind_Ready(ID3D12Device* dev)
{
    if (!g_dev) { g_dev = dev; g_dev->AddRef(); }     // the generators' own device, kept for the session
    return dev == g_dev && MakeProgram();
}

bool FgBehind_Make(ID3D12Device* dev, UINT w, UINT h, bool hud)
{
    FgBehind_Release();
    if (!w || !h || !FgBehind_Ready(dev)) return false;
    const UINT tw = (w + 15) / 16, th = (h + 15) / 16;
    const struct { UINT w, h; DXGI_FORMAT f; } d[kTextures] = { { (w + 3) / 4, (h + 3) / 4, DXGI_FORMAT_R16G16B16A16_FLOAT }, { tw, th, DXGI_FORMAT_R16G16B16A16_FLOAT }, { tw, th, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                                                { tw, th, DXGI_FORMAT_R16_FLOAT }, { w, h, DXGI_FORMAT_R8G8B8A8_UNORM }, { w, h, DXGI_FORMAT_R8G8B8A8_UNORM } };
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    for (int i = 0; i < (hud ? kTextures : (int)kHud); ++i) {
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = d[i].w; rd.Height = d[i].h; rd.DepthOrArraySize = rd.MipLevels = 1; rd.Format = d[i].f; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, i >= kScene ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void**)&g_tex[i]);
        if (FAILED(hr)) { Log("frame generation: blurred panels are left as they are (texture %d: 0x%08X)", i, (unsigned)hr); FgBehind_Release(); return false; }
    }
    g_w = w; g_h = h; g_ok = true;
    return true;
}

void FgBehind_Release() { for (auto& t : g_tex) Drop(t); g_ok = false; }

FgBehind FgBehind_Run(ID3D12GraphicsCommandList* cl, int slot, ID3D12Resource* scene, ID3D12Resource* final)
{
    if (!g_ok || slot < 0 || slot >= kSlots) return {};
    constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // what each step reads and writes: t0..t4, u0, u1 (every place is filled: the oldest hardware wants that)
    ID3D12Resource* const use[kSteps][kTable] = {
        { scene, final, scene, scene, scene, g_tex[kQuarter], nullptr },
        { scene, final, g_tex[kQuarter], scene, scene, g_tex[kA], g_tex[kB] },
        { scene, final, scene, g_tex[kA], g_tex[kB], g_tex[kLevelMap], nullptr },
        { scene, final, g_tex[kQuarter], g_tex[kLevelMap], scene, g_tex[kScene], g_tex[kHud] } };
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_heap->GetCPUDescriptorHandleForHeapStart(); c.ptr += (SIZE_T)slot * kSteps * kTable * g_step;
    D3D12_GPU_DESCRIPTOR_HANDLE t = g_heap->GetGPUDescriptorHandleForHeapStart(); t.ptr += (UINT64)slot * kSteps * kTable * g_step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC none{}; none.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (const auto& s : use) for (int i = 0; i < kTable; ++i, c.ptr += g_step)
        if (i < 5) g_dev->CreateShaderResourceView(s[i], nullptr, c); else g_dev->CreateUnorderedAccessView(s[i], nullptr, s[i] ? nullptr : &none, c);

    const UINT qw = (g_w + 3) / 4, qh = (g_h + 3) / 4, tw = (g_w + 15) / 16, th = (g_h + 15) / 16;
    struct { float inv[2], invQ[2]; UINT tiles[2], hud, pad; } k = { { 1.0f / g_w, 1.0f / g_h }, { 0.25f / qw, 0.25f / qh }, { tw, th }, g_tex[kHud] ? 1u : 0u, 0 };
    cl->SetDescriptorHeaps(1, &g_heap); cl->SetComputeRootSignature(g_root); cl->SetComputeRoot32BitConstants(1, 8, &k, 0);
    auto step = [&](int i, UINT x, UINT y) { cl->SetPipelineState(g_pso[i]); cl->SetComputeRootDescriptorTable(0, { t.ptr + (UINT64)i * kTable * g_step }); cl->Dispatch(x, y, 1); };
    Barriers(cl, { scene, final }, D3D12_RESOURCE_STATE_COMMON, kRead);
    step(0, (qw + 7) / 8, (qh + 7) / 8);
    Barriers(cl, { g_tex[kQuarter] }, kWrite, kRead);
    step(1, tw, th);
    Barriers(cl, { g_tex[kA], g_tex[kB] }, kWrite, kRead);
    step(2, (tw + 7) / 8, (th + 7) / 8);
    Barriers(cl, { g_tex[kLevelMap] }, kWrite, kRead);
    Barriers(cl, { g_tex[kScene] }, D3D12_RESOURCE_STATE_COMMON, kWrite);
    if (g_tex[kHud]) Barriers(cl, { g_tex[kHud] }, D3D12_RESOURCE_STATE_COMMON, kWrite);
    step(3, (g_w + 7) / 8, (g_h + 7) / 8);
    Barriers(cl, { g_tex[kQuarter], g_tex[kA], g_tex[kB], g_tex[kLevelMap] }, kRead, kWrite);
    Barriers(cl, { g_tex[kScene] }, kWrite, D3D12_RESOURCE_STATE_COMMON);
    if (g_tex[kHud]) Barriers(cl, { g_tex[kHud] }, kWrite, D3D12_RESOURCE_STATE_COMMON);
    Barriers(cl, { scene, final }, kRead, D3D12_RESOURCE_STATE_COMMON);
    return { g_tex[kScene], g_tex[kHud] };
}
