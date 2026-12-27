// relink_hook frame generation underneath ReShade: the finished picture without HUD (see fgunder.h).
#define WIN32_LEAN_AND_MEAN
#include "fgunder.h"
#include "fgbehind.h"
#include "overlay.h"
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {
const char* kShader = R"HLSL(
#define RS "DescriptorTable(SRV(t0, numDescriptors = 5), UAV(u0)), RootConstants(num32BitConstants = 8, b0), UAV(u1), UAV(u2), UAV(u3)"
cbuffer C : register(b0) { uint2 size; uint2 off; uint hdr; uint curve; float limit; uint same; };
Texture2D<float4> tA : register(t0); Texture2D<float4> tB : register(t1); Texture2D<float4> tC : register(t2); Texture2D<float4> tD : register(t3); Texture2D<float4> tE : register(t4);
RWTexture2D<unorm float4> o : register(u0);
RWStructuredBuffer<uint> hist : register(u1);                               // [all, this frame][curve][colour][256 in][512 out]; all: fades from frame to frame
RWStructuredBuffer<float> lut : register(u2);                               // [curve][measured, filled][colour][256]
RWStructuredBuffer<uint> stat : register(u3);                               // samples with HUD, samples, 1: taken as one picture, test: samples the second curve gets wrong, [4 + 2 * curve]: colours with a clear answer, those with a new one

float3 Pq(float3 c) { const float3 y = pow(saturate(c), 0.1593017578); return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375); }
float UnPq(float e) { const float p = pow(saturate(e), 1 / 78.84375); return pow(max(p - 0.8359375, 0) / (18.8515625 - 18.6875 * p), 1 / 0.1593017578); }
// The scene as light, white at 203 nits as RenoDX has it. Towards the display's limit RenoDX dims a dot as a whole, so the curve is for its
// brightest colour (measured: 0.0 % of the dots are off by more than 4/255 that way, 1.3 % with a curve for each colour).
float3 Light(float3 c) { return max(mul(float3x3(0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956), pow(max(c, 0), 2.2)), 0) * 203 / 10000; }
float Top(float3 c) { return max(c.x, max(c.y, c.z)); }
float One(uint n, uint c, float x) {
    const float p = clamp(x * 256 - 0.5, 0, 255); const uint i = min((uint)p, 254), at = (n * 2 + 1) * 768 + c * 256 + i;
    return lerp(lut[at], lut[at + 1], p - i);
}
float3 Curve(uint n, float3 x) { return float3(One(n, 0, x.x), One(n, 1, x.y), One(n, 2, x.z)); }

// curve 0: tA scene, tB early.  curve 1: tA early, tB final, tC the scene in early's colours
[RootSignature(RS)] [numthreads(8, 8, 1)] void Count(uint3 id : SV_DispatchThreadID) {
    const uint2 p = id.xy * 4 + off; if (any(p >= size)) return;
    const float3 a = curve ? tA[p].rgb : Pq(Top(Light(tA[p].rgb))), b = curve ? tB[p].rgb : Top(tB[p].rgb);
    const uint3 x = min((uint3)(saturate(a) * 256), 255), y = min((uint3)(saturate(b) * 512), 511);
    for (uint c = 0; c < 3; ++c) InterlockedAdd(hist[786432 + ((curve * 3 + c) * 256 + x[c]) * 512 + y[c]], 16);
    if (curve) { InterlockedAdd(stat[1], 1); if (any(abs(tC[p].rgb - a) > limit)) InterlockedAdd(stat[0], 1); }
}
struct Answer { uint2 sum, best, mode; };                                   // x: the last frames and this one, y: this one alone
Answer Most(uint at, uint now) {                                            // the most frequent answer
    Answer a; a.sum = a.best = a.mode = 0; uint2 w[5] = { (uint2)0, (uint2)0, (uint2)0, (uint2)0, (uint2)0 };
    for (uint i = 0; i < 512; ++i) {
        const uint2 v = uint2(hist[at + i] + hist[now + i], hist[now + i]); a.sum += v; w[i % 5] = v;
        const uint2 s = w[0] + w[1] + w[2] + w[3] + w[4]; a.mode = s > a.best ? i : a.mode; a.best = max(a.best, s);
    }
    return a;
}
// Most colours have a clear answer in this frame alone and it is another one than before: the brightness was changed. One colour alone says
// nothing, that can be a panel that opened in front of a plain sky.
[RootSignature(RS)] [numthreads(64, 1, 1)] void Vote(uint3 id : SV_DispatchThreadID) {
    if (id.x >= 768) return;
    const uint at = (curve * 768 + id.x) * 512; const Answer a = Most(at, 786432 + at);
    if (a.sum.y < 512 || a.best.y * 2 <= a.sum.y || a.sum.x <= a.sum.y) return;
    InterlockedAdd(stat[4 + 2 * curve], 1); if (a.mode.y > a.mode.x + 3 || a.mode.x > a.mode.y + 3) InterlockedAdd(stat[5 + 2 * curve], 1);
}
[RootSignature(RS)] [numthreads(64, 1, 1)] void Learn(uint3 id : SV_DispatchThreadID) { // most frequent answer, and the mean around it
    if (id.x >= 768) return;
    const uint at = (curve * 768 + id.x) * 512, now = 786432 + at; const Answer a = Most(at, now); uint i;
    const bool jump = !(same & 2) && stat[4 + 2 * curve] >= 12 && stat[5 + 2 * curve] * 2 > stat[4 + 2 * curve]; const uint top = jump ? a.mode.y : a.mode.x;
    float m = 0, n = 0;
    for (uint k = top < 6 ? 0 : top - 6; k <= min(top + 2, 511); ++k) { const float v = jump ? hist[now + k] : hist[at + k] + hist[now + k]; m += v * (k + 0.5); n += v; }
    lut[curve * 1536 + id.x] = (jump ? a.sum.y >= 64 : a.sum.x >= 256) && n > 0 ? m / n / 512 : -1;
    for (i = 0; i < 512; ++i) { hist[at + i] = jump ? hist[now + i] : (hist[at + i] + hist[now + i]) * 7 / 8; hist[now + i] = 0; }
}
[RootSignature(RS)] [numthreads(64, 1, 1)] void Fill(uint3 id : SV_DispatchThreadID) { // colours the picture does not have: from their neighbours
    if (id.x >= 768) return;
    const uint b = curve * 1536, c = id.x / 256 * 256; const int i = id.x % 256; int l = -1, r = 256, n;
    for (n = 0; n <= i; ++n) if (lut[b + c + n] >= 0) l = n;
    for (n = 255; n >= i; --n) if (lut[b + c + n] >= 0) r = n;
    float v = (i + 0.5) / 256;
    const float x = lut[b + c + max(l, 0)], y = lut[b + c + min(r, 255)];   // never past the end: nothing checks these buffers' borders
    if (l >= 0 && r < 256) v = l == r ? x : lerp(x, y, (float)(i - l) / max(r - l, 1));
    else if (l >= 0) v = x + (float)(i - l) / 256;
    else if (r < 256) v = y - (float)(r - i) / 256;
    lut[b + 768 + id.x] = saturate(v);
}
[RootSignature(RS)] [numthreads(8, 8, 1)] void Predict(uint3 id : SV_DispatchThreadID) { // the scene in early's colours
    float3 s = tA[id.xy].rgb;
    if (hdr) { s = Light(s); const float t = Top(s); s = Pq(s * (UnPq(One(0, 0, Pq(t).x)) / max(t, 1e-7))); }
    o[id.xy] = float4(s, 1);
}
[RootSignature(RS)] [numthreads(8, 8, 1)] void Apply(uint3 id : SV_DispatchThreadID) { // tA that, tB early, tC final, tD that with the blur of the game's panels
    float3 c = tC[id.xy].rgb;
    if (!stat[2]) {
        bool on = false;
        for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x) { const int2 p = clamp((int2)id.xy + int2(x, y), 0, (int2)size - 1); if (any(abs(tA[p].rgb - tB[p].rgb) > limit)) on = true; }
        if (on) c = (same & 1) ? tD[id.xy].rgb : Curve(1, tD[id.xy].rgb);
    }
    o[id.xy] = float4(c, 1);
}
[RootSignature(RS)] [numthreads(1, 1, 1)] void Clear() { stat[0] = stat[1] = stat[3] = stat[4] = stat[5] = stat[6] = stat[7] = 0; }
// How solid the HUD is. From one picture alone that can't be told where it is darker than the scene. But what stays the same while the scene
// behind it changes is solid, and stays so until it changes. tA scene, tB the last one, tC finished picture, tD the last one, tE the last result.
[RootSignature(RS)] [numthreads(8, 8, 1)] void Still(uint3 id : SV_DispatchThreadID) {
    const float3 h = tA[id.xy].rgb, f = tC[id.xy].rgb; float s = 0;
    if (curve) {
        const float3 a = abs(h - tB[id.xy].rgb), b = abs(f - tD[id.xy].rgb); const float dh = max(a.x, max(a.y, a.z)), df = max(b.x, max(b.y, b.z));
        if (dh > 0.02 && any(abs(h - f) > 1.5 / 255)) s = 1 - saturate(df / max(dh, 0.02) - 0.05);
        if (df < 0.004) s = max(s, tE[id.xy].r);                            // also while something of the same colour passes behind it
    }
    o[id.xy] = s;
}
[RootSignature(RS)] [numthreads(8, 8, 1)] void Check(uint3 id : SV_DispatchThreadID) {
    const uint2 p = id.xy * 4 + off; if (any(p >= size)) return;
    if (any(abs(Curve(1, tA[p].rgb) - tB[p].rgb) > 6.0 / 255)) InterlockedAdd(stat[3], 1);
}
[RootSignature(RS)] [numthreads(1, 1, 1)] void Judge() {                    // nearly everything differs: a menu over the whole picture. Two limits, or it could flicker
    bool one = stat[0] * 10 >= stat[1] * (stat[2] ? 6 : 7);
    if (hdr) {                                                              // a panel of one colour over most of it: the same answer to nearly every brightness
        uint n = 0, flat = 0, last = 0; float was = -1;                     // never lut[-1], not even in a branch not taken: the compiler reads both sides
        for (uint i = 0; i < 256; ++i) { const float v = lut[i]; if (v >= 0) { if (was >= 0) { ++n; if (abs(v - was) < 0.25 * (i - last) / 256) ++flat; } last = i; was = v; } }
        if (n >= 16 && flat * 2 > n) one = true;
    }
    stat[2] = one ? 1 : 0;
}
)HLSL";

#ifdef RELINK_DEV
constexpr bool kTests = true;
bool Asked(const wchar_t* name) { wchar_t ev[8]; return DevEnv(name, ev, 8) && ev[0] == L'1'; }
#else
constexpr bool kTests = false;
constexpr bool Asked(const wchar_t*) { return false; }
#endif
enum { kCount, kLearn, kFill, kPredict, kApply, kClear, kJudge, kStill, kCheck, kVote, kSteps };
constexpr int kSlots = 3, kUses = 5, kTable = 6;          // the tables: count 0, predict, count 1, apply, still
template <class T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
ID3D12Device* g_dev = nullptr; UINT g_w = 0, g_h = 0, g_step = 0, g_frame = 0; bool g_hdr = false;
ID3D12RootSignature* g_root = nullptr; ID3D12PipelineState* g_pso[kSteps] = {}; ID3D12DescriptorHeap* g_heap = nullptr;
bool g_still = false;                               // the last frame left its solid HUD
ID3D12Resource *g_pred = nullptr, *g_out[2] = {}, *g_solid[2] = {}, *g_last = nullptr, *g_hist = nullptr, *g_lut = nullptr, *g_stat = nullptr, *g_read = nullptr;

bool MakeProgram()
{
    static bool tried = false; if (tried) return g_heap != nullptr; tried = true;
    static const char* const kName[kSteps] = { "Count", "Learn", "Fill", "Predict", "Apply", "Clear", "Judge", "Still", "Check", "Vote" };
    HRESULT hr = S_OK; ID3DBlob* err = nullptr;
    for (int i = 0; i < kSteps && SUCCEEDED(hr); ++i) {
        if (i == kCheck && !kTests) continue;
        ID3DBlob* cs = nullptr; Drop(err);
        hr = D3DCompile(kShader, strlen(kShader), "relink_fgunder", nullptr, nullptr, kName[i], "cs_5_0", 0, 0, &cs, &err);
        if (SUCCEEDED(hr) && !g_root) hr = g_dev->CreateRootSignature(0, cs->GetBufferPointer(), cs->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&g_root);
        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_root; pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
            hr = g_dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_pso[i]);
        }
        Drop(cs);
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kSlots * kUses * kTable; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(hr)) hr = g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&g_heap);
    g_step = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (FAILED(hr)) Log("frame generation: no separate HUD underneath ReShade (0x%08X)%s%.300s", (unsigned)hr, err ? ": " : "", err ? (const char*)err->GetBufferPointer() : "");
    Drop(err);
    return SUCCEEDED(hr);
}
} // namespace

void FgUnder_Release() { Drop(g_pred); Drop(g_last); for (int i = 0; i < 2; ++i) { Drop(g_out[i]); Drop(g_solid[i]); } Drop(g_hist); Drop(g_lut); Drop(g_stat); Drop(g_read); }

bool FgUnder_Make(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT f)
{
    FgUnder_Release();
    if (!g_dev) { g_dev = dev; g_dev->AddRef(); }
    if (dev != g_dev || !MakeProgram()) return false;
    g_w = w; g_h = h; g_hdr = f == DXGI_FORMAT_R10G10B10A2_UNORM; g_frame = 0;
    HRESULT hr = S_OK;
    auto make = [&](ID3D12Resource*& r, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_DIMENSION dim, UINT64 rw, UINT rh, DXGI_FORMAT rf, D3D12_RESOURCE_STATES st) {
        if (FAILED(hr)) return;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = heap; const bool buf = dim == D3D12_RESOURCE_DIMENSION_BUFFER;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = dim; rd.Width = rw; rd.Height = rh; rd.DepthOrArraySize = rd.MipLevels = 1; rd.Format = rf; rd.SampleDesc.Count = 1;
        rd.Layout = buf ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN; rd.Flags = heap == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, __uuidof(ID3D12Resource), (void**)&r);
    };
    const auto tex = D3D12_RESOURCE_DIMENSION_TEXTURE2D, buf = D3D12_RESOURCE_DIMENSION_BUFFER; const auto gpu = D3D12_HEAP_TYPE_DEFAULT; const auto common = D3D12_RESOURCE_STATE_COMMON;
    make(g_pred, gpu, tex, w, h, f, common); make(g_last, gpu, tex, w, h, f, common);
    for (int i = 0; i < 2; ++i) { make(g_out[i], gpu, tex, w, h, f, common); make(g_solid[i], gpu, tex, w, h, DXGI_FORMAT_R8_UNORM, common); }
    make(g_hist, gpu, buf, 2 * 2 * 768 * 512 * 4, 1, DXGI_FORMAT_UNKNOWN, common); make(g_lut, gpu, buf, 2 * 1536 * 4, 1, DXGI_FORMAT_UNKNOWN, common); make(g_stat, gpu, buf, 32, 1, DXGI_FORMAT_UNKNOWN, common);
    make(g_read, D3D12_HEAP_TYPE_READBACK, buf, 16 * kSlots, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(hr)) { Log("frame generation: no separate HUD underneath ReShade (textures: 0x%08X)", (unsigned)hr); FgUnder_Release(); return false; }
    return true;
}

ID3D12Resource* FgUnder_Run(ID3D12GraphicsCommandList* cl, int slot, ID3D12Resource* scene, ID3D12Resource* early, ID3D12Resource* final, bool behind, ID3D12Resource** solid)
{
    if (solid) *solid = nullptr;
    if (!g_read || slot < 0 || slot >= kSlots) return nullptr;
    ID3D12Resource *const out = g_out[g_frame % 2], *const was = g_out[(g_frame + 1) % 2], *const firm = g_solid[g_frame % 2], *const firmWas = g_solid[(g_frame + 1) % 2];
    constexpr D3D12_RESOURCE_STATES kNone = D3D12_RESOURCE_STATE_COMMON, kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto turn = [&](std::initializer_list<ID3D12Resource*> r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER v[6]; UINT n = 0;
        for (ID3D12Resource* x : r) { if (n && v[n - 1].Transition.pResource == x) continue; v[n] = {}; v[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; v[n].Transition = { x, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b }; ++n; }
        cl->ResourceBarrier(n, v);
    };
    D3D12_CPU_DESCRIPTOR_HANDLE c0 = g_heap->GetCPUDescriptorHandleForHeapStart(); D3D12_GPU_DESCRIPTOR_HANDLE t0 = g_heap->GetGPUDescriptorHandleForHeapStart();
    const UINT64 mine = (UINT64)slot * kUses * kTable * g_step;
    auto table = [&](int use, ID3D12Resource* a, ID3D12Resource* b, ID3D12Resource* c, ID3D12Resource* d, ID3D12Resource* to, ID3D12Resource* e = nullptr) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{ c0.ptr + (SIZE_T)(mine + (UINT64)use * kTable * g_step) };
        for (ID3D12Resource* r : { a, b, c, d, e ? e : a }) { g_dev->CreateShaderResourceView(r, nullptr, h); h.ptr += g_step; }
        g_dev->CreateUnorderedAccessView(to, nullptr, nullptr, h);
    };
    static const bool slowly = Asked(L"RELINK_TEST_FG_UNDERSLOW"); // test: without noticing a change of brightness, for comparison
    struct { UINT size[2], off[2], hdr, curve; float limit; UINT same; } k = { { g_w, g_h }, { g_frame % 4, g_frame / 4 % 4 }, g_hdr ? 1u : 0u, 0, (g_hdr ? 4.0f : 1.5f) / 255, (early == final ? 1u : 0u) | (slowly ? 2u : 0u) };
    auto begin = [&] {                             // FgBehind_Run leaves its own set-up behind
        cl->SetDescriptorHeaps(1, &g_heap); cl->SetComputeRootSignature(g_root);
        cl->SetComputeRootUnorderedAccessView(2, g_hist->GetGPUVirtualAddress()); cl->SetComputeRootUnorderedAccessView(3, g_lut->GetGPUVirtualAddress()); cl->SetComputeRootUnorderedAccessView(4, g_stat->GetGPUVirtualAddress());
    };
    auto step = [&](int i, int use, UINT x, UINT y) {
        cl->SetPipelineState(g_pso[i]); cl->SetComputeRootDescriptorTable(0, { t0.ptr + mine + (UINT64)use * kTable * g_step }); cl->SetComputeRoot32BitConstants(1, 8, &k, 0); cl->Dispatch(x, y, 1);
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; cl->ResourceBarrier(1, &b);
    };
    const UINT gx = (g_w + 7) / 8, gy = (g_h + 7) / 8, sx = (g_w + 31) / 32, sy = (g_h + 31) / 32;
    table(0, scene, early, early, early, out); table(1, scene, early, early, early, g_pred); table(2, early, final, g_pred, early, out);

    turn({ scene, early, final }, kNone, kRead); turn({ g_pred }, kNone, kWrite);
    begin(); step(kClear, 0, 1, 1);
    if (g_hdr) { step(kCount, 0, sx, sy); step(kVote, 0, 12, 1); step(kLearn, 0, 12, 1); step(kFill, 0, 12, 1); }
    step(kPredict, 1, gx, gy);
    turn({ g_pred }, kWrite, kRead);
    k.curve = 1; step(kCount, 2, sx, sy); if (!(k.same & 1)) { step(kVote, 2, 12, 1); step(kLearn, 2, 12, 1); step(kFill, 2, 12, 1); }
    step(kJudge, 2, 1, 1);
#ifdef RELINK_DEV
    static const bool check = Asked(L"RELINK_TEST_FG_UNDERCHECK");
    if (check && !(k.same & 1)) step(kCheck, 2, sx, sy);
#else
    constexpr bool check = false;
#endif
    ID3D12Resource* blurred = nullptr;
    if (behind) {
        turn({ g_pred, early }, kRead, kNone); blurred = FgBehind_Run(cl, slot, g_pred, early).scene; turn({ g_pred, early }, kNone, kRead);
        begin();
    }
    table(3, g_pred, early, final, blurred ? blurred : g_pred, out);
    if (blurred) turn({ blurred }, kNone, kRead);
    turn({ out }, kNone, kWrite);
    step(kApply, 3, gx, gy);
    if (blurred) turn({ blurred }, kRead, kNone);
    if (solid) {
        turn({ out }, kWrite, kRead); turn({ was, firmWas, g_last }, kNone, kRead); turn({ firm }, kNone, kWrite);
        table(4, out, was, final, g_last, firm, firmWas); k.curve = g_frame > 0 && g_still; step(kStill, 4, gx, gy); // the first one has none before it
        turn({ out, was, firmWas }, kRead, kNone); turn({ firm }, kWrite, kNone);
        turn({ g_last }, kRead, D3D12_RESOURCE_STATE_COPY_DEST); turn({ final }, kRead, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyResource(g_last, final);
        turn({ g_last }, D3D12_RESOURCE_STATE_COPY_DEST, kNone); turn({ final }, D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
        *solid = firm;
    } else turn({ out }, kWrite, kNone);           // Intel's generator puts the HUD on itself
    g_still = solid != nullptr;
    turn({ scene, early, final, g_pred }, kRead, kNone);
    if (g_frame >= kSlots && (check || g_frame % 300 == 200)) {             // what this slot's last frame left: the card is done with it
        UINT* v = nullptr; const D3D12_RANGE all{ 0, 16 * kSlots }, no{ 0, 0 };
        if (SUCCEEDED(g_read->Map(0, &all, (void**)&v))) {
            const UINT* s = v + slot * 4; [[maybe_unused]] const double wrong = s[1] ? 100.0 * s[3] / s[1] : 0;
            static int said = 0;
            if (g_frame % 300 == 200 && (kTests || said++ < 2)) Log("frame generation: HUD in %.1f %% of the picture%s", s[1] ? 100.0 * s[0] / s[1] : 0.0, s[2] ? ": too much, taken as one picture" : "");
#ifdef RELINK_DEV
            static int logs = 0; if (check && wrong > 2 && logs++ < 80) Log("test: frame %u, colours wrong in %.1f %% of the picture", g_frame - kSlots, wrong);
            static int more = 0; if (check && s[1] && s[0] * 5 > s[1] && more++ < 6000) Log("test: frame %u, HUD taken to be in %.1f %% of the picture", g_frame - kSlots, 100.0 * s[0] / s[1]);
#endif
            g_read->Unmap(0, &no);
        }
    }
    turn({ g_stat }, kWrite, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->CopyBufferRegion(g_read, slot * 16, g_stat, 0, 16); turn({ g_stat }, D3D12_RESOURCE_STATE_COPY_SOURCE, kWrite);
#ifdef RELINK_DEV
    static const int at = [] { wchar_t ev[16]; return DevEnv(L"RELINK_TEST_FG_UNDERDUMP", ev, 16) ? _wtoi(ev) : 0; }(); // the pictures in between as raw files, at that frame
    static ID3D12Resource* raw[5] = {}; static D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[5];
    if (at && (int)g_frame == at) {
        ID3D12Resource* const src[5] = { scene, early, final, g_pred, out };
        for (int i = 0; i < 5; ++i) {
            D3D12_RESOURCE_DESC d = src[i]->GetDesc(), bd{}; UINT64 bytes = 0; g_dev->GetCopyableFootprints(&d, 0, 1, 0, &fp[i], nullptr, nullptr, &bytes);
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&raw[i]))) continue;
            D3D12_TEXTURE_COPY_LOCATION to{}, from{}; to.pResource = raw[i]; to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint = fp[i]; from.pResource = src[i]; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            turn({ src[i] }, kNone, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr); turn({ src[i] }, D3D12_RESOURCE_STATE_COPY_SOURCE, kNone);
        }
    }
    if (at && (int)g_frame == at + 10) for (int i = 0; i < 5; ++i) if (raw[i]) {
        static const char* const name[5] = { "scene", "early", "final", "pred", "out" }; char n[64]; snprintf(n, sizeof(n), "under_%s_%d_%u_%u.raw", name[i], (int)fp[i].Footprint.Format, fp[i].Footprint.RowPitch, fp[i].Footprint.Height);
        void* v = nullptr; FILE* f = nullptr; if (SUCCEEDED(raw[i]->Map(0, nullptr, &v))) { if (!fopen_s(&f, n, "wb") && f) { fwrite(v, 1, (size_t)fp[i].Footprint.RowPitch * fp[i].Footprint.Height, f); fclose(f); } raw[i]->Unmap(0, nullptr); }
        Drop(raw[i]);
    }
#endif
    ++g_frame;
    return out;
}
