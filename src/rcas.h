// RCAS sharpening shader shared by DLSS and XeSS (after AMD FidelityFX FSR 1, MIT). Entry CSRcas, cs_5_0:
// t0 input, u0 output (RGBA8 UNORM), b0 { float sharpness = exp2(-stops); uint2 size; float pad; }.
#pragma once

#include "hdrmod.h"
#include <string>
inline const char* const kRcasShader = R"(
// RCAS (robust contrast-adaptive sharpening), after AMD FidelityFX FSR 1 (MIT): a 5-tap cross whose negative lobe is
// limited so the result never leaves the neighbourhood's min/max (no ringing). gSharp = exp2(-stops), 1 = strongest.
Texture2D<float4> tRcasIn : register(t0);
RWTexture2D<unorm float4> uRcasOut : register(u0);
cbuffer cbRcas : register(b0) { float gSharp; uint2 gSize; float gPad; };
[numthreads(8, 8, 1)]
void CSRcas(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gSize.x || id.y >= gSize.y) return;
    int2 p = int2(id.xy), hi = int2(gSize) - 1;
    float4 e4 = tRcasIn.Load(int3(p, 0));
    float3 e = e4.rgb;
    float3 b = tRcasIn.Load(int3(clamp(p + int2(0, -1), 0, hi), 0)).rgb;
    float3 d = tRcasIn.Load(int3(clamp(p + int2(-1, 0), 0, hi), 0)).rgb;
    float3 f = tRcasIn.Load(int3(clamp(p + int2(1, 0), 0, hi), 0)).rgb;
    float3 h = tRcasIn.Load(int3(clamp(p + int2(0, 1), 0, hi), 0)).rgb;
    float3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
    float3 hitMin = min(mn4, e) / max(4.0 * mx4, 1e-5);
    float3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -1e-5);
    float3 l3 = max(-hitMin, hitMax);
    float lobe = max(-0.1875, min(max(l3.r, max(l3.g, l3.b)), 0.0)) * gSharp; // 0.1875 = FSR_RCAS_LIMIT (1/4 - 1/16)
    float3 c = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    uRcasOut[id.xy] = float4(saturate(c), e4.a);
}
)";
// With an HDR mod the pictures are 16-bit float: then the target is not declared as "unorm".
inline std::string RcasSource()
{
    std::string s = kRcasShader; const std::string from = "RWTexture2D<unorm float4>";
    if (HdrMod_On()) if (const size_t at = s.find(from); at != std::string::npos) s.replace(at, from.size(), "RWTexture2D<float4>");
    return s;
}
